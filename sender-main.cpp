#define DEBUG_PRINT 1

#include <libopencm3/stm32/rcc.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/usart.h>
#include <libopencm3/stm32/spi.h>
#include <libopencm3/cm3/nvic.h>

#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#if DEBUG_PRINT
#include <stdio.h>
#include <libopencm3/cm3/scs.h>
#endif

extern "C" {
#include "delay.h"
void spi1_isr(void);
void spi2_isr(void);
#if DEBUG_PRINT
int _write(int file, char *ptr, int len);
#endif
}

#if DEBUG_PRINT
int _write(int file, char *ptr, int len)
{
    (void)file;
    if (!(SCS_DHCSR & SCS_DHCSR_C_DEBUGEN)) return len;
    uint32_t args[3] = {1, (uint32_t)ptr, (uint32_t)len};
    register uint32_t r0 asm("r0") = 5;
    register uint32_t r1 asm("r1") = (uint32_t)args;
    asm volatile("bkpt 0xAB" : "+r"(r0) : "r"(r1) : "memory");
    return len;
}
#endif

/* ================= Выводы управления E32 ================================== */
#define E32_M0_PORT   GPIOB
#define E32_M0_PIN    GPIO3   /* PB3 */
#define E32_M1_PORT   GPIOB
#define E32_M1_PIN    GPIO4   /* PB4 */
#define E32_AUX_PORT  GPIOE
#define E32_AUX_PIN   GPIO0   /* PE0 */

#define E32_MODE_M0 0
#define E32_MODE_M1 0
#define E32_STARTUP_DELAY_MS 1000u
#define E32_STARTUP_AUX_TIMEOUT_MS 2000u
#define E32_SPED_9600_AIR19K2  0x1D

/* ================= Протокол SPI и радио =================================== */
#define LEGACY_HALL_SYNC    0xAAu
#define LEGACY_HALL_SIZE    7u
#define LEGACY_ENCODER_SYNC 0xA5u
#define LEGACY_ENCODER_SIZE 9u
#define TELEMETRY_SYNC      0xA6u
#define TELEMETRY_VERSION   0x01u
#define TELEMETRY_TYPE_ENCODER 0x01u
#define TELEMETRY_TYPE_HALL 0x02u
#define TELEMETRY_HEADER_SIZE 5u
#define TELEMETRY_MAX_PAYLOAD 48u
#define ENCODER_PAYLOAD_SIZE 6u
#define HALL_PAYLOAD_SIZE   5u
#define ENCODER_FRAME_SIZE (TELEMETRY_HEADER_SIZE + ENCODER_PAYLOAD_SIZE + 1u)
#define SPI_BUF_SIZE        128u

static volatile uint8_t  spi_buf[2][SPI_BUF_SIZE];
static volatile uint16_t spi_len[2] = {0, 0};
static uint8_t hall_seq[2] = {0, 0};
static bool radio_ok = false;

static void spi_rx_isr_common(uint32_t spi, uint8_t ch)
{
    if (SPI_SR(spi) & SPI_SR_RXNE) {
        uint8_t c = (uint8_t)(spi_read(spi) & 0xFF);
        gpio_toggle(GPIOD, ch == 0 ? GPIO13 : GPIO15);
        if (spi_len[ch] < SPI_BUF_SIZE) {
            spi_buf[ch][spi_len[ch]++] = c;
        }
    }
    if (SPI_SR(spi) & SPI_SR_OVR) {
        (void)spi_read(spi);
        (void)SPI_SR(spi);
        spi_len[ch] = 0;
    }
}

void spi1_isr(void)
{
    spi_rx_isr_common(SPI1, 0); /* Master 1 */
}

void spi2_isr(void)
{
    spi_rx_isr_common(SPI2, 1); /* Master 2 */
}

static uint8_t xor_crc(const uint8_t *d, uint8_t n)
{
    uint8_t c = 0;
    while (n--) {
        c ^= *d++;
    }
    return c;
}

static uint8_t crc8(const uint8_t *data, uint8_t len)
{
    uint8_t crc = 0;
    while (len--) {
        crc ^= *data++;
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

/* Возвращает полную длину корректного кадра в начале буфера. */
static uint8_t spi_frame_size(const uint8_t *frame, unsigned available)
{
    uint8_t size;
    switch (frame[0]) {
    case LEGACY_HALL_SYNC:
        if (available < LEGACY_HALL_SIZE ||
            xor_crc(frame, LEGACY_HALL_SIZE - 1u) != frame[LEGACY_HALL_SIZE - 1u]) {
            return 0;
        }
        return LEGACY_HALL_SIZE;
    case LEGACY_ENCODER_SYNC:
        size = LEGACY_ENCODER_SIZE;
        break;
    case TELEMETRY_SYNC:
        if (available < TELEMETRY_HEADER_SIZE || frame[1] != TELEMETRY_VERSION ||
            frame[2] == 0 || frame[4] > TELEMETRY_MAX_PAYLOAD) {
            return 0;
        }
        size = (uint8_t)(TELEMETRY_HEADER_SIZE + frame[4] + 1u);
        break;
    default:
        return 0;
    }

    if (available < size || crc8(frame, (uint8_t)(size - 1u)) != frame[size - 1u]) {
        return 0;
    }
    return size;
}

/* A6 VERSION TYPE SEQ LEN DATA CRC8. The checksum covers the header and DATA. */
static uint8_t encode_frame(uint8_t *out, uint8_t type, uint8_t seq,
                            const uint8_t *payload, uint8_t payload_size)
{
    out[0] = TELEMETRY_SYNC;
    out[1] = TELEMETRY_VERSION;
    out[2] = type;
    out[3] = seq;
    out[4] = payload_size;
    memcpy(&out[TELEMETRY_HEADER_SIZE], payload, payload_size);
    uint8_t checksum_index = (uint8_t)(TELEMETRY_HEADER_SIZE + payload_size);
    out[checksum_index] = crc8(out, checksum_index);
    return (uint8_t)(checksum_index + 1u);
}

/* ================= Инициализация железа =================================== */
static void clock_setup(void)
{
    rcc_clock_setup_pll(&rcc_hse_8mhz_3v3[RCC_CLOCK_3V3_168MHZ]);

    rcc_periph_clock_enable(RCC_GPIOA);
    rcc_periph_clock_enable(RCC_GPIOB);
    rcc_periph_clock_enable(RCC_GPIOD);
    rcc_periph_clock_enable(RCC_GPIOE);
    rcc_periph_clock_enable(RCC_USART2);
    rcc_periph_clock_enable(RCC_SPI1);
    rcc_periph_clock_enable(RCC_SPI2);
}

static void gpio_setup(void)
{
    /* Светодиоды PD12..PD15 */
    gpio_mode_setup(GPIOD, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE,
                    GPIO12 | GPIO13 | GPIO14 | GPIO15);
    gpio_clear(GPIOD, GPIO12 | GPIO13 | GPIO14 | GPIO15);

    /* PA2 (TX), PA3 (RX) -> USART2 (E32) */
    gpio_mode_setup(GPIOA, GPIO_MODE_AF, GPIO_PUPD_PULLUP, GPIO2 | GPIO3);
    gpio_set_af(GPIOA, GPIO_AF7, GPIO2 | GPIO3);

    /* E32 M0 -> PB3, M1 -> PB4, AUX -> PE0 */
    gpio_mode_setup(E32_M0_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, E32_M0_PIN);
    gpio_mode_setup(E32_M1_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, E32_M1_PIN);
    gpio_mode_setup(E32_AUX_PORT, GPIO_MODE_INPUT, GPIO_PUPD_PULLUP, E32_AUX_PIN);

    /* Отключаем встроенный акселерометр Discovery (PE3 = 1) */
    gpio_mode_setup(GPIOE, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, GPIO3);
    gpio_set(GPIOE, GPIO3);
}

static void usart_setup(void)
{
    usart_set_baudrate(USART2, 9600);
    usart_set_databits(USART2, 8);
    usart_set_stopbits(USART2, USART_STOPBITS_1);
    usart_set_parity(USART2, USART_PARITY_NONE);
    usart_set_flow_control(USART2, USART_FLOWCONTROL_NONE);
    usart_set_mode(USART2, USART_MODE_TX_RX);
    usart_enable(USART2);
}

static void spi_slaves_setup(void)
{
    /* SPI1 Slave (Master 1): PA4=NSS, PA5=SCK, PA6=MISO, PA7=MOSI, AF5 */
    gpio_mode_setup(GPIOA, GPIO_MODE_AF, GPIO_PUPD_NONE,
                    GPIO4 | GPIO5 | GPIO6 | GPIO7);
    gpio_set_output_options(GPIOA, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, GPIO6);
    gpio_set_af(GPIOA, GPIO_AF5, GPIO4 | GPIO5 | GPIO6 | GPIO7);

    rcc_periph_reset_pulse(RST_SPI1);
    SPI_CR1(SPI1) = SPI_CR1_CPHA_CLK_TRANSITION_1 |
                    SPI_CR1_CPOL_CLK_TO_0_WHEN_IDLE |
                    SPI_CR1_MSBFIRST;
    SPI_CR2(SPI1) |= SPI_CR2_RXNEIE;
    nvic_enable_irq(NVIC_SPI1_IRQ);
    spi_enable(SPI1);

    /* SPI2 Slave (Master 2): PB12=NSS, PB13=SCK, PB14=MISO, PB15=MOSI, AF5 */
    gpio_mode_setup(GPIOB, GPIO_MODE_AF, GPIO_PUPD_NONE,
                    GPIO12 | GPIO13 | GPIO14 | GPIO15);
    gpio_set_output_options(GPIOB, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, GPIO14);
    gpio_set_af(GPIOB, GPIO_AF5, GPIO12 | GPIO13 | GPIO14 | GPIO15);

    rcc_periph_reset_pulse(RST_SPI2);
    SPI_CR1(SPI2) = SPI_CR1_CPHA_CLK_TRANSITION_1 |
                    SPI_CR1_CPOL_CLK_TO_0_WHEN_IDLE |
                    SPI_CR1_MSBFIRST;
    SPI_CR2(SPI2) |= SPI_CR2_RXNEIE;
    nvic_enable_irq(NVIC_SPI2_IRQ);
    spi_enable(SPI2);
}

/* ================= Работа с E32 (оригинальная схема) ====================== */
static int e32_wait_aux_high(uint32_t timeout_ms)
{
    uint32_t start = millis();
    while (gpio_get(E32_AUX_PORT, E32_AUX_PIN) == 0) {
        if (millis() - start > timeout_ms)
            return -1;
    }
    return 0;
}

static int e32_apply_mode(void)
{
    if (e32_wait_aux_high(1000) < 0) return -1;
    if (E32_MODE_M0) gpio_set(E32_M0_PORT, E32_M0_PIN);
    else             gpio_clear(E32_M0_PORT, E32_M0_PIN);
    if (E32_MODE_M1) gpio_set(E32_M1_PORT, E32_M1_PIN);
    else             gpio_clear(E32_M1_PORT, E32_M1_PIN);
    delay_ms(2);
    if (e32_wait_aux_high(1000) < 0)
        return -1;
    delay_ms(2);
    return 0;
}

static int e32_alive_by_aux(void)
{
    if (e32_wait_aux_high(1000) < 0)
        return -1;

    gpio_clear(E32_M0_PORT, E32_M0_PIN);
    gpio_clear(E32_M1_PORT, E32_M1_PIN);
    delay_ms(1);
    if (e32_wait_aux_high(1000) < 0)
        return -3;

    gpio_set(E32_M0_PORT, E32_M0_PIN);
    gpio_set(E32_M1_PORT, E32_M1_PIN);
    delay_ms(1);
    if (e32_wait_aux_high(1000) < 0)
        return -3;

    return 0;
}

static int e32_check(void)
{
    uint8_t resp[4];

    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);

    delay_ms(2);
    usart_send_blocking(USART2, 0xC3);
    usart_send_blocking(USART2, 0xC3);
    usart_send_blocking(USART2, 0xC3);

    for (uint8_t i = 0; i < 4; i++) {
        uint32_t start = millis();
        while (!usart_get_flag(USART2, USART_SR_RXNE)) {
            if (millis() - start > 300)
                return -1;
        }
        resp[i] = (uint8_t)usart_recv(USART2);
    }

    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);

    return (resp[0] == 0xC3) ? 0 : -1;
}

static int e32_set_air_19k2(void)
{
    uint8_t cfg[6];

    gpio_set(E32_M0_PORT, E32_M0_PIN);
    gpio_set(E32_M1_PORT, E32_M1_PIN);
    if (e32_wait_aux_high(1000) < 0)
        return -1;
    delay_ms(2);

    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);

    usart_send_blocking(USART2, 0xC1);
    usart_send_blocking(USART2, 0xC1);
    usart_send_blocking(USART2, 0xC1);
    for (uint8_t i = 0; i < 6; i++) {
        uint32_t start = millis();
        while (!usart_get_flag(USART2, USART_SR_RXNE)) {
            if (millis() - start > 300)
                return -1;
        }
        cfg[i] = (uint8_t)usart_recv(USART2);
    }

    if (cfg[3] == E32_SPED_9600_AIR19K2)
        return 0;

    cfg[0] = 0xC0;
    cfg[3] = E32_SPED_9600_AIR19K2;
    for (uint8_t i = 0; i < 6; i++)
        usart_send_blocking(USART2, cfg[i]);

    for (uint8_t i = 0; i < 6; i++) {
        uint32_t start = millis();
        while (!usart_get_flag(USART2, USART_SR_RXNE)) {
            if (millis() - start > 300)
                return -1;
        }
        if ((uint8_t)usart_recv(USART2) != cfg[i])
            return -1;
    }

    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);

    return 0;
}

static bool radio_send(const uint8_t *p, uint8_t n)
{
    if (e32_wait_aux_high(100) < 0)
        return false;

    while (n--) {
        usart_send_blocking(USART2, *p++);
    }
    return true;
}

/* ================= Обработка SPI и пересылка в радио ====================== */
static void handle_spi_channel(uint8_t ch, uint8_t master_id,
                               uint32_t nss_port, uint16_t nss_pin,
                               uint8_t irq)
{
    if (!gpio_get(nss_port, nss_pin) || spi_len[ch] == 0)
        return;

    uint8_t buf[SPI_BUF_SIZE];
    nvic_disable_irq(irq);
    if (!gpio_get(nss_port, nss_pin)) {
        nvic_enable_irq(irq);
        return;
    }
    uint16_t len = spi_len[ch];
    for (uint16_t j = 0; j < len; j++) {
        buf[j] = spi_buf[ch][j];
    }
    spi_len[ch] = 0;
    nvic_enable_irq(irq);

    bool found = false;
    for (unsigned i = 0; i < len; i++) {
        const uint8_t *frame = &buf[i];
        uint8_t input_size = spi_frame_size(frame, len - i);
        if (input_size == 0)
            continue;

        found = true;
        uint8_t output_size = input_size;
        uint8_t converted[ENCODER_FRAME_SIZE];
        if (frame[0] == LEGACY_HALL_SYNC) {
            uint8_t payload[HALL_PAYLOAD_SIZE];
            memcpy(payload, &frame[1], sizeof payload);
            payload[0] &= 0x03u;
            output_size = encode_frame(converted, TELEMETRY_TYPE_HALL, hall_seq[ch]++,
                                       payload, sizeof payload);
            frame = converted;
        } else if (frame[0] == LEGACY_ENCODER_SYNC) {
            output_size = encode_frame(converted, TELEMETRY_TYPE_ENCODER, frame[1],
                                       &frame[2], ENCODER_PAYLOAD_SIZE);
            frame = converted;
        }

        bool sent = radio_ok && radio_send(frame, output_size);
        if (sent) {
            gpio_toggle(GPIOD, GPIO12); /* зелёный мигает при каждой отправке по радио */
        }

#if DEBUG_PRINT
        printf("M%u -> %02X, %u bytes | radio=%s\n", (unsigned)master_id,
               (unsigned)frame[0], (unsigned)output_size,
               sent ? "SENT" : (radio_ok ? "SKIP(AUX LOW)" : "SKIP(E32 ERR)"));
#endif

        i += input_size - 1u;
    }

#if DEBUG_PRINT
    if (!found) {
        printf("M%u RAW(%u):", (unsigned)master_id, (unsigned)len);
        for (uint16_t k = 0; k < len; k++) {
            printf(" %02X", (unsigned)buf[k]);
        }
        printf("\n");
    }
#else
    (void)found;
    (void)master_id;
#endif
}

/* ================= main =================================================== */
int main(void)
{
    clock_setup();
    gpio_setup();
    delay_setup();
    usart_setup();

    /* AUX может быть высоким из-за подтяжки, пока E32 ещё запускается. */
    delay_ms(E32_STARTUP_DELAY_MS);
    bool e32_started = e32_wait_aux_high(E32_STARTUP_AUX_TIMEOUT_MS) == 0;
    if (e32_started)
        delay_ms(2);
    spi_slaves_setup();

    int module_ok = -1;
    for (int attempt = 0; e32_started && attempt < 3 && module_ok != 0; attempt++) {
        int aux_err = e32_alive_by_aux();
        if (aux_err == 0)
            module_ok = e32_check();
        else if (aux_err == -1)
            break;
        e32_apply_mode();
        if (module_ok != 0)
            delay_ms(300);
    }

    if (module_ok == 0) {
        int config_ok = e32_set_air_19k2();
        int mode_ok = e32_apply_mode();
        radio_ok = config_ok == 0 && mode_ok == 0;
    }
    if (radio_ok) {
        gpio_set(GPIOD, GPIO12);   /* зелёный: E32 готов */
    } else {
        gpio_set(GPIOD, GPIO14);   /* красный: ошибка E32 */
    }

#if DEBUG_PRINT
    static char dbg_buf[160];
    setvbuf(stdout, dbg_buf, _IOLBF, sizeof(dbg_buf));
    printf("SPI1+SPI2 -> E32 relay started | E32=%s\n",
           radio_ok ? "OK (air 19.2k)" : (e32_started ? "FAIL" : "FAIL (STARTUP AUX LOW)"));
#endif

    while (1) {
        handle_spi_channel(0, 1, GPIOA, GPIO4,  NVIC_SPI1_IRQ); /* Master 1 */
        handle_spi_channel(1, 2, GPIOB, GPIO12, NVIC_SPI2_IRQ); /* Master 2 */
    }
}
