#include <libopencm3/stm32/rcc.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/usart.h>
#include <libopencm3/stm32/i2c.h>
#include <libopencm3/stm32/spi.h>
#include <libopencm3/cm3/nvic.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <limits.h>
#include <stdlib.h>

#include "delay.h"
#include "i2c_lcd.h"

#define E32_M0_PORT   GPIOB
#define E32_M0_PIN    GPIO3   /* PB3 */
#define E32_M1_PORT   GPIOB
#define E32_M1_PIN    GPIO4   /* PB4 */
#define E32_AUX_PORT  GPIOE
#define E32_AUX_PIN   GPIO0   /* PE0 */

/* SPI принимает кадры A5, UART — A5 и A6. */
#define FRAME_SYNC  0xA5u
#define FLAG_Z      0x80u
#define FRAME_LEN   9u
#define TELEMETRY_SYNC 0xA6u
#define TELEMETRY_VERSION 1u
#define TELEMETRY_TYPE_ENCODER 0x01u
#define TELEMETRY_TYPE_HALL 0x02u
#define TELEMETRY_HEADER_SIZE 5u
#define TELEMETRY_MAX_PAYLOAD 48u
#define TELEMETRY_MAX_FRAME (TELEMETRY_HEADER_SIZE + TELEMETRY_MAX_PAYLOAD + 1u)

#define SPI_BUF_SIZE 96
static volatile char     spi_buf[SPI_BUF_SIZE];
static volatile uint16_t spi_len = 0;

void spi1_isr(void)
{
    if (SPI_SR(SPI1) & SPI_SR_RXNE) {
        char c = (char)(spi_read(SPI1) & 0xFF);
        if (spi_len < SPI_BUF_SIZE - 1)
            spi_buf[spi_len++] = c;
    }
    /* Переполнение: кадр испорчен, накапливаем заново */
    if (SPI_SR(SPI1) & SPI_SR_OVR) {
        (void)spi_read(SPI1);   /* чтение DR, затем SR — сброс OVR */
        spi_len = 0;
    }
}

static void spi_slave_setup(void)
{
    rcc_periph_clock_enable(RCC_SPI1);

    /* SPI1, AF5: PA4 NSS, PA5 SCK, PA6 MISO, PA7 MOSI. */
    gpio_mode_setup(GPIOA, GPIO_MODE_AF, GPIO_PUPD_NONE,
                    GPIO4 | GPIO5 | GPIO6 | GPIO7);
    gpio_set_output_options(GPIOA, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, GPIO6);
    gpio_set_af(GPIOA, GPIO_AF5, GPIO4 | GPIO5 | GPIO6 | GPIO7);

    /* Ведомое устройство с аппаратным NSS, SPI mode 0, MSB first. */
    SPI_CR1(SPI1) = SPI_CR1_CPHA_CLK_TRANSITION_1 |
                    SPI_CR1_CPOL_CLK_TO_0_WHEN_IDLE |
                    SPI_CR1_MSBFIRST;
    SPI_CR2(SPI1) |= SPI_CR2_RXNEIE;

    nvic_enable_irq(NVIC_SPI1_IRQ);
    spi_enable(SPI1);
}

/* CRC-8, полином 0x07, начальное значение 0 — как на мастере */
static uint8_t crc8(const uint8_t *d, uint8_t n)
{
    uint8_t c = 0;
    while (n--) {
        c ^= *d++;
        for (uint8_t i = 0; i < 8; i++)
            c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
    }
    return c;
}

#define RX_BUF_SIZE 128
static volatile uint8_t  rx_buf[RX_BUF_SIZE];
static volatile uint16_t rx_len = 0;
static volatile uint32_t first_rx_ms;
static volatile uint32_t last_rx_ms;

#define PACKET_TIMEOUT_MS 50   /* 50 мс тишины = оборванный хвост, выбросить */

/* Результаты диагностики — читаются отладчиком через SWD. */
volatile int g_diag_a, g_diag_r, g_diag_w, g_diag_n;
volatile int g_alive_wake_len;   /* длительность провала AUX при пробуждении, мс; -1 = не было */

/* Прерывание накапливает байты. Границы кадров определяет главный цикл. */
void usart2_isr(void)
{
    if (usart_get_flag(USART2, USART_SR_RXNE)) {
        uint8_t c = (uint8_t)usart_recv(USART2);
        uint32_t now = millis();
        if (rx_len == 0)
            first_rx_ms = now;
        if (rx_len < RX_BUF_SIZE)
            rx_buf[rx_len++] = c;
        last_rx_ms = now;
    }
}

static bool g_radio_ok;

static void lcd_show_two(const char *l0, const char *l1)
{
    char b0[17], b1[17];
    snprintf(b0, sizeof b0, "%-16.16s", l0);
    snprintf(b1, sizeof b1, "%-16.16s", l1);
    lcd_set_cursor(0, 0);
    lcd_print(b0);
    lcd_set_cursor(0, 1);
    lcd_print(b1);
}

static void radio_send(const uint8_t *p, uint8_t n)
{
    while (n--)
        usart_send_blocking(USART2, *p++);
}

#define SENSOR_ACTIVE_MS 2500u
static bool encoder_seen, hall_seen, showing_hall;
static uint32_t encoder_ms, hall_ms;
static char encoder_line[40], hall_line[32];

static void frame_handle(uint8_t seq, int32_t angle_d, uint8_t dir, int8_t z_rev)
{
    static int32_t last_angle = INT32_MIN;
    static int last_dir = INT32_MIN;
    int d = (dir & 0x7F) == 1 ? 1 : (dir & 0x7F) == 2 ? -1 : 0;
    encoder_seen = true;
    encoder_ms = millis();
    snprintf(encoder_line, sizeof encoder_line, "A%s%ld.%ld D%+d",
             angle_d < 0 ? "-" : "",
             labs((long)(angle_d / 10)), labs((long)(angle_d % 10)), d);

    if (hall_seen && encoder_ms - hall_ms < SENSOR_ACTIVE_MS) {
        lcd_show_two(encoder_line, hall_line);
        showing_hall = true;
        return;
    }

    if (dir & FLAG_Z) {
        char zl[17];
        snprintf(zl, sizeof zl, "Z N=%d", z_rev);
        lcd_show_two("MARK Z", zl);
    }

    if (!showing_hall && angle_d == last_angle && d == last_dir)
        return;
    showing_hall = false;
    last_angle = angle_d;
    last_dir = d;

    char l0[17];
    snprintf(l0, sizeof l0, "SEQ %u", seq);
    lcd_show_two(l0, encoder_line);
}

static void hall_frame_handle(const uint8_t *payload)
{
    unsigned mv = payload[1] | ((unsigned)payload[2] << 8);
    int diff = (int16_t)(payload[3] | ((uint16_t)payload[4] << 8));
    char state = !(payload[0] & 0x01u) ? 'E' : (payload[0] & 0x02u) ? 'F' : '-';
    hall_seen = true;
    showing_hall = true;
    hall_ms = millis();
    snprintf(hall_line, sizeof hall_line, "H%u %+d %c", mv, diff, state);
    lcd_show_two(encoder_seen && hall_ms - encoder_ms < SENSOR_ACTIVE_MS ?
                 encoder_line : "HALL (mV)", hall_line);
}

static void encoder_frame_handle(uint8_t seq, const uint8_t *payload)
{
    int32_t angle_d = (int32_t)((uint32_t)payload[0] | ((uint32_t)payload[1] << 8) |
                                ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24));
    frame_handle(seq, angle_d, payload[4], (int8_t)payload[5]);
}

/* Возвращает смещение незавершённого кадра или длину буфера. */
static uint16_t radio_parse(const uint8_t *buf, uint16_t len, bool timeout)
{
    uint16_t pos = 0;
    while (pos < len) {
        const uint8_t *frame = &buf[pos];
        uint16_t available = (uint16_t)(len - pos);
        uint8_t size;
        if (frame[0] == FRAME_SYNC) {
            size = FRAME_LEN;
        } else if (frame[0] == TELEMETRY_SYNC) {
            if (available < TELEMETRY_HEADER_SIZE && !timeout)
                break;
            if (available < TELEMETRY_HEADER_SIZE || frame[1] != TELEMETRY_VERSION ||
                frame[2] == 0 || frame[4] > TELEMETRY_MAX_PAYLOAD) {
                pos++;
                continue;
            }
            size = (uint8_t)(TELEMETRY_HEADER_SIZE + frame[4] + 1u);
        } else {
            pos++;
            continue;
        }

        if (available < size && !timeout)
            break;
        if (available < size || crc8(frame, (uint8_t)(size - 1u)) != frame[size - 1u]) {
            pos++;
            continue;
        }
        if (frame[0] == FRAME_SYNC)
            encoder_frame_handle(frame[1], &frame[2]);
        else if (frame[2] == TELEMETRY_TYPE_ENCODER && frame[4] == 6u)
            encoder_frame_handle(frame[3], &frame[TELEMETRY_HEADER_SIZE]);
        else if (frame[2] == TELEMETRY_TYPE_HALL && frame[4] == 5u)
            hall_frame_handle(&frame[TELEMETRY_HEADER_SIZE]);
        pos = (uint16_t)(pos + size);
    }
    return pos;
}

static void radio_receive(void)
{
    static uint8_t pending[RX_BUF_SIZE + TELEMETRY_MAX_FRAME];
    static uint16_t tail;
    static uint32_t tail_ms;

    if (rx_len == 0 && (tail == 0 || millis() - tail_ms <= PACKET_TIMEOUT_MS))
        return;

    nvic_disable_irq(NVIC_USART2_IRQ);
    uint16_t received = rx_len;
    uint32_t first = first_rx_ms;
    uint32_t last = last_rx_ms;
    for (uint16_t i = 0; i < received; i++)
        pending[tail + i] = rx_buf[i];
    rx_len = 0;
    nvic_enable_irq(NVIC_USART2_IRQ);

    if (tail > 0 && (received > 0 ? first : millis()) - tail_ms > PACKET_TIMEOUT_MS) {
        radio_parse(pending, tail, true);
        memmove(pending, &pending[tail], received);
        tail = 0;
    }
    if (received == 0)
        return;

    uint16_t total = (uint16_t)(tail + received);
    uint16_t consumed = radio_parse(pending, total, false);
    tail = (uint16_t)(total - consumed);
    memmove(pending, &pending[consumed], tail);
    tail_ms = last;
}

/* Инициализация железа */
static void clock_setup(void)
{
    rcc_clock_setup_pll(&rcc_hse_8mhz_3v3[RCC_CLOCK_3V3_168MHZ]);

    rcc_periph_clock_enable(RCC_GPIOA);
    rcc_periph_clock_enable(RCC_GPIOB);
    rcc_periph_clock_enable(RCC_GPIOE);
    rcc_periph_clock_enable(RCC_USART2);
    rcc_periph_clock_enable(RCC_I2C1);
}

static void gpio_setup(void)
{
    /* PA2 (TX), PA3 (RX) -> USART2, альтернативная функция 7 — линия к E32 */
    gpio_mode_setup(GPIOA, GPIO_MODE_AF, GPIO_PUPD_PULLUP, GPIO2 | GPIO3);
    gpio_set_af(GPIOA, GPIO_AF7, GPIO2 | GPIO3);

    /* PB6 (SCL), PB7 (SDA) -> I2C1, AF4, open-drain — линия к LCD */
    gpio_mode_setup(GPIOB, GPIO_MODE_AF, GPIO_PUPD_PULLUP, GPIO6 | GPIO7);
    gpio_set_output_options(GPIOB, GPIO_OTYPE_OD, GPIO_OSPEED_50MHZ, GPIO6 | GPIO7);
    gpio_set_af(GPIOB, GPIO_AF4, GPIO6 | GPIO7);

    gpio_mode_setup(E32_M0_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, E32_M0_PIN);
    gpio_mode_setup(E32_M1_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, E32_M1_PIN);

    gpio_mode_setup(E32_AUX_PORT, GPIO_MODE_INPUT, GPIO_PUPD_PULLUP, E32_AUX_PIN);
}

static void usart_setup(void)
{
    usart_set_baudrate(USART2, 9600);
    usart_set_databits(USART2, 8);
    usart_set_stopbits(USART2, USART_STOPBITS_1);
    usart_set_parity(USART2, USART_PARITY_NONE);
    usart_set_flow_control(USART2, USART_FLOWCONTROL_NONE);
    usart_set_mode(USART2, USART_MODE_TX_RX);

    usart_enable_rx_interrupt(USART2);
    nvic_enable_irq(NVIC_USART2_IRQ);

    usart_enable(USART2);
}

static void i2c_setup(void)
{
    i2c_peripheral_disable(I2C1);
    rcc_periph_reset_pulse(RST_I2C1);
    i2c_peripheral_disable(I2C1);
    i2c_set_speed(I2C1, i2c_speed_sm_100k, rcc_apb1_frequency / 1000000);
    i2c_peripheral_enable(I2C1);
}

/* Работа с E32 */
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
    if (e32_wait_aux_high(1000) < 0)
        return -1;
    gpio_clear(E32_M0_PORT, E32_M0_PIN);
    gpio_clear(E32_M1_PORT, E32_M1_PIN);
    delay_ms(2);   /* AUX может опуститься только после переключения режима. */
    if (e32_wait_aux_high(1000) < 0)
        return -1;
    delay_ms(2);
    return 0;
}

/* Длительность изменения AUX в мс или -1, если уровень не изменился. */
static int e32_trace_aux(uint32_t window_ms)
{
    uint32_t start = millis();
    uint8_t was = gpio_get(E32_AUX_PORT, E32_AUX_PIN) ? 1 : 0;
    while ((gpio_get(E32_AUX_PORT, E32_AUX_PIN) ? 1 : 0) == was) {
        if (millis() - start > window_ms)
            return -1;
    }
    uint8_t now = !was;
    uint32_t changed = millis();
    while ((gpio_get(E32_AUX_PORT, E32_AUX_PIN) ? 1 : 0) == now) {
        if (millis() - start > window_ms)
            break;
    }
    return (int)(millis() - changed);
}

static int e32_alive_by_aux(void)
{
    if (e32_wait_aux_high(1000) < 0)
        return -1;

    gpio_clear(E32_M0_PORT, E32_M0_PIN);
    gpio_clear(E32_M1_PORT, E32_M1_PIN);
    delay_ms(1);
    g_alive_wake_len = e32_trace_aux(500);
    if (e32_wait_aux_high(1000) < 0)
        return -3;

    gpio_set(E32_M0_PORT, E32_M0_PIN);
    gpio_set(E32_M1_PORT, E32_M1_PIN);
    delay_ms(2);
    return e32_wait_aux_high(1000) < 0 ? -3 : 0;
}

/* C3 запрашивает версию E32 в режиме настройки. */
static int e32_check(void)
{
    uint8_t resp[4];

    nvic_disable_irq(NVIC_USART2_IRQ);
    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);

    delay_ms(2);
    usart_send_blocking(USART2, 0xC3);
    usart_send_blocking(USART2, 0xC3);
    usart_send_blocking(USART2, 0xC3);

    for (uint8_t i = 0; i < sizeof resp; i++) {
        uint32_t start = millis();
        while (!usart_get_flag(USART2, USART_SR_RXNE)) {
            if (millis() - start > 300) {
                nvic_enable_irq(NVIC_USART2_IRQ);
                return -1;
            }
        }
        resp[i] = (uint8_t)usart_recv(USART2);
    }

    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);
    nvic_enable_irq(NVIC_USART2_IRQ);
    return resp[0] == 0xC3 ? 0 : -1;
}

/* Настройка E32: скорость в эфире */
/* SPED = 0x1D: UART 9600 8N1, радио 19.2 кбит/с.
 * C1 читает параметры, C0 сохраняет их в памяти E32. */
#define E32_SPED_9600_AIR19K2  0x1D
#define E32_CONFIG_SIZE 6u
#define E32_CONFIG_READ_TIMEOUT_MS 500u
#define E32_CONFIG_ECHO_TIMEOUT_MS 300u

enum e32_config_result {
    E32_CONFIG_OK,
    E32_CONFIG_AUX_LOW,
    E32_CONFIG_READ_FAILED,
    E32_CONFIG_VERIFY_FAILED,
};

struct e32_config_reply {
    uint8_t count;
    uint8_t header;
};

static uint8_t e32_receive_config(uint8_t *cfg, uint32_t timeout_ms)
{
    uint32_t start = millis();
    for (uint8_t i = 0; i < E32_CONFIG_SIZE; i++) {
        while (!usart_get_flag(USART2, USART_SR_RXNE)) {
            if (millis() - start > timeout_ms)
                return i;
        }
        cfg[i] = (uint8_t)usart_recv(USART2);
    }
    return E32_CONFIG_SIZE;
}

static bool e32_read_config(uint8_t *cfg, struct e32_config_reply *reply)
{
    static const uint8_t request[] = {0xC1, 0xC1, 0xC1};
    *reply = (struct e32_config_reply){0};
    while (usart_get_flag(USART2, USART_SR_RXNE))
        (void)usart_recv(USART2);
    radio_send(request, sizeof request);
    reply->count = e32_receive_config(cfg, E32_CONFIG_READ_TIMEOUT_MS);
    if (reply->count > 0)
        reply->header = cfg[0];
    return reply->count == E32_CONFIG_SIZE && reply->header >= 0xC0 && reply->header <= 0xC2;
}

static enum e32_config_result e32_update_config(struct e32_config_reply *reply)
{
    uint8_t cfg[E32_CONFIG_SIZE], readback[E32_CONFIG_SIZE];
    if (!e32_read_config(cfg, reply))
        return E32_CONFIG_READ_FAILED;
    if (cfg[3] == E32_SPED_9600_AIR19K2)
        return E32_CONFIG_OK;

    cfg[0] = 0xC0;
    cfg[3] = E32_SPED_9600_AIR19K2;
    radio_send(cfg, sizeof cfg);

    /* Вычитываем возможное эхо C0 и запрашиваем действующие параметры. */
    (void)e32_receive_config(readback, E32_CONFIG_ECHO_TIMEOUT_MS);
    if (e32_wait_aux_high(1000) < 0)
        return E32_CONFIG_AUX_LOW;
    delay_ms(2);
    if (!e32_read_config(readback, reply) ||
        memcmp(&cfg[1], &readback[1], E32_CONFIG_SIZE - 1u) != 0)
        return E32_CONFIG_VERIFY_FAILED;
    return E32_CONFIG_OK;
}

/* После ответа на C3 E32 уже находится в режиме настройки. */
static enum e32_config_result e32_set_air_19k2(struct e32_config_reply *reply)
{
    if (e32_wait_aux_high(1000) < 0)
        return E32_CONFIG_AUX_LOW;
    delay_ms(2);

    nvic_disable_irq(NVIC_USART2_IRQ);
    enum e32_config_result result = e32_update_config(reply);
    nvic_enable_irq(NVIC_USART2_IRQ);
    return result;
}

/* Диагностика E32 на ЖКИ.
 * A и R — уровни AUX и RX с подтяжкой вниз. W — низкий AUX после
 * пробуждения. Mxy — уровни M1/M0 на STM32. n — число байтов ответа C3. */
static int pin_read_pulldown(uint32_t port, uint16_t pin)
{
    gpio_mode_setup(port, GPIO_MODE_INPUT, GPIO_PUPD_PULLDOWN, pin);
    delay_ms(5);
    int v = gpio_get(port, pin) ? 1 : 0;
    gpio_mode_setup(port, GPIO_MODE_INPUT, GPIO_PUPD_PULLUP, pin);
    delay_ms(1);
    return v;
}

static void e32_diag_screen(void)
{
    uint8_t buf[6] = {0};
    int n = 0, w = 0;
    char l1[17], l2[17];

    nvic_disable_irq(NVIC_USART2_IRQ);

    gpio_set(E32_M0_PORT, E32_M0_PIN);
    gpio_set(E32_M1_PORT, E32_M1_PIN);
    e32_wait_aux_high(1000);
    delay_ms(2);

    int a = pin_read_pulldown(E32_AUX_PORT, E32_AUX_PIN);
    int r = pin_read_pulldown(GPIOA, GPIO3);
    gpio_mode_setup(GPIOA, GPIO_MODE_AF, GPIO_PUPD_PULLUP, GPIO3);
    gpio_set_af(GPIOA, GPIO_AF7, GPIO3);

    int m0  = gpio_get(E32_M0_PORT, E32_M0_PIN)   ? 1 : 0;
    int m1  = gpio_get(E32_M1_PORT, E32_M1_PIN)   ? 1 : 0;

    gpio_clear(E32_M0_PORT, E32_M0_PIN);
    gpio_clear(E32_M1_PORT, E32_M1_PIN);
    uint32_t start = millis();
    while (millis() - start < 200) {
        if (!gpio_get(E32_AUX_PORT, E32_AUX_PIN)) {
            w = 1;
            break;
        }
    }
    e32_wait_aux_high(1000);

    /* C3 работает при M0=M1=1. */
    gpio_set(E32_M0_PORT, E32_M0_PIN);
    gpio_set(E32_M1_PORT, E32_M1_PIN);
    e32_wait_aux_high(1000);
    delay_ms(2);

    while (usart_get_flag(USART2, USART_SR_RXNE))
        usart_recv(USART2);

    usart_send_blocking(USART2, 0xC3);
    usart_send_blocking(USART2, 0xC3);
    usart_send_blocking(USART2, 0xC3);

    while (n < 6) {
        start = millis();
        uint32_t tmo = (n == 0) ? 1000 : 200;
        while (!usart_get_flag(USART2, USART_SR_RXNE)) {
            if (millis() - start > tmo)
                goto done;
        }
        buf[n++] = (uint8_t)usart_recv(USART2);
    }
done:
    nvic_enable_irq(NVIC_USART2_IRQ);

    g_diag_a = a;
    g_diag_r = r;
    g_diag_w = w;
    g_diag_n = n;

    snprintf(l1, sizeof(l1), "A%d R%d W%d M%d%d n=%d", a, r, w, m1, m0, n);
    snprintf(l2, sizeof(l2), "%02X%02X%02X%02X%02X%02X",
             buf[0], buf[1], buf[2], buf[3], buf[4], buf[5]);

    lcd_clear();
    lcd_set_cursor(0, 0);
    lcd_print(l1);
    lcd_set_cursor(0, 1);
    lcd_print(l2);
}

/* Поиск адреса LCD на шине I2C */
static bool i2c_probe_address(uint32_t i2c, uint8_t addr7)
{
    uint32_t timeout;

    i2c_send_start(i2c);

    timeout = 100000;
    while (!(I2C_SR1(i2c) & I2C_SR1_SB) && --timeout) {
    }
    if (!timeout) {
        i2c_send_stop(i2c);
        return false;
    }

    i2c_send_7bit_address(i2c, addr7, I2C_WRITE);

    timeout = 100000;
    while (!(I2C_SR1(i2c) & (I2C_SR1_ADDR | I2C_SR1_AF)) && --timeout) {
    }

    bool ack = (I2C_SR1(i2c) & I2C_SR1_ADDR) != 0;

    if (I2C_SR1(i2c) & I2C_SR1_AF) {
        I2C_SR1(i2c) &= ~(uint32_t)I2C_SR1_AF;
    }
    if (ack) {
        (void)I2C_SR2(i2c); /* обязательное чтение SR2 для очистки ADDR */
    }

    i2c_send_stop(i2c);
    delay_us(100);
    return ack;
}

static uint8_t i2c_find_lcd_address(void)
{
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        if (i2c_probe_address(I2C1, addr)) {
            return addr;
        }
    }
    return 0x27; /* ничего не нашли — пробуем самый частый адрес по умолчанию */
}

int main(void)
{
    clock_setup();
    gpio_setup();
    delay_setup();
    usart_setup();
    i2c_setup();
    spi_slave_setup();

    e32_wait_aux_high(2000);

    uint8_t addr = i2c_find_lcd_address();
    lcd_set_address(addr);
    lcd_init();
    lcd_show_two("BOOT", "spi-tlm v2");

    int module_ok = -1;
    int aux_err = -1;
    for (int attempt = 0; attempt < 3 && module_ok != 0; attempt++) {
        aux_err = e32_alive_by_aux();
        if (aux_err == 0)
            module_ok = e32_check();
        else if (aux_err == -1)
            break;
        if (module_ok != 0) {
            e32_apply_mode();
            delay_ms(300);
        }
    }

    if (module_ok == 0) {
        lcd_show_two("E32 OK", "cfg air...");
        struct e32_config_reply reply;
        enum e32_config_result cfg_result = e32_set_air_19k2(&reply);
        g_radio_ok = e32_apply_mode() == 0;
        char read_status[17];
        const char *status;
        switch (cfg_result) {
        case E32_CONFIG_AUX_LOW:       status = "CFG AUX LOW"; break;
        case E32_CONFIG_READ_FAILED:
            if (reply.count == 0) {
                status = "C1 NO REPLY";
            } else {
                snprintf(read_status, sizeof read_status, "C1 n=%u h=%02X",
                         (unsigned)reply.count, (unsigned)reply.header);
                status = read_status;
            }
            break;
        case E32_CONFIG_VERIFY_FAILED: status = "CFG VERIFY ERR"; break;
        default: status = g_radio_ok ? "air 19.2k" : "MODE AUX LOW"; break;
        }
        lcd_show_two("E32 OK", status);
    }
    else if (aux_err == -1)
        lcd_show_two("E32 AUX LOW!", "");
    else if (aux_err == -3)
        lcd_show_two("E32 BUSY!", "");
    else {
        lcd_show_two("E32 NO ANSWER", "");
        delay_ms(2000);
        e32_diag_screen();
    }

    while (1) {
        /* Высокий NSS означает конец передачи SPI. */
        if (gpio_get(GPIOA, GPIO4) && spi_len > 0) {
            uint8_t buf[SPI_BUF_SIZE];
            nvic_disable_irq(NVIC_SPI1_IRQ);
            uint16_t len = spi_len;
            memcpy(buf, (const char *)spi_buf, len);
            spi_len = 0;
            nvic_enable_irq(NVIC_SPI1_IRQ);

            for (uint16_t i = 0; i + FRAME_LEN <= len; i++) {
                if (buf[i] != FRAME_SYNC)
                    continue;
                if (crc8(&buf[i], FRAME_LEN - 1) != buf[i + FRAME_LEN - 1])
                    continue;

                if (g_radio_ok)
                    radio_send(&buf[i], FRAME_LEN);
                encoder_frame_handle(buf[i + 1], &buf[i + 2]);
                i += FRAME_LEN - 1;
            }
        }

        radio_receive();
    }
}
