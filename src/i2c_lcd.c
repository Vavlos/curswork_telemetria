#include <libopencm3/stm32/i2c.h>
#include "i2c_lcd.h"
#include "delay.h"

/* PCF8574: P0=RS, P1=RW, P2=E, P3=подсветка, P4–P7=D4–D7. */
#define LCD_RS        0x01
#define LCD_ENABLE    0x04
#define LCD_BACKLIGHT 0x08

static uint8_t lcd_addr = 0x27;

/* Ограничиваем ожидание, чтобы сбой ЖКИ не блокировал приём телеметрии. */
static void i2c_write_byte(uint8_t data)
{
    uint32_t tmo;

    i2c_send_start(I2C1);
    tmo = 100000;
    while (!(I2C_SR1(I2C1) & I2C_SR1_SB) && --tmo) {}
    if (!tmo) goto fail;

    i2c_send_7bit_address(I2C1, lcd_addr, I2C_WRITE);
    tmo = 100000;
    while (!(I2C_SR1(I2C1) & (I2C_SR1_ADDR | I2C_SR1_AF)) && --tmo) {}
    if (!tmo) goto fail;
    if (I2C_SR1(I2C1) & I2C_SR1_AF) {
        I2C_SR1(I2C1) &= ~(uint32_t)I2C_SR1_AF;
        goto fail;
    }
    (void)I2C_SR2(I2C1);                /* сброс ADDR */

    i2c_send_data(I2C1, data);
    tmo = 100000;
    while (!(I2C_SR1(I2C1) & I2C_SR1_BTF) && --tmo) {}
    if (!tmo) goto fail;

    i2c_send_stop(I2C1);
    return;

fail:
    i2c_send_stop(I2C1);
    i2c_peripheral_disable(I2C1);
    delay_us(10);
    i2c_peripheral_enable(I2C1);
}

void lcd_set_address(uint8_t addr)
{
    lcd_addr = addr;
}

static void lcd_pulse(uint8_t data)
{
    i2c_write_byte(data | LCD_ENABLE);
    delay_us(1);
    i2c_write_byte(data & (uint8_t)~LCD_ENABLE);
    delay_us(50);
}

static void lcd_write4(uint8_t nibble_hi, uint8_t mode)
{
    uint8_t data = (uint8_t)((nibble_hi & 0xF0) | mode | LCD_BACKLIGHT);
    i2c_write_byte(data);
    lcd_pulse(data);
}

static void lcd_send(uint8_t value, uint8_t mode)
{
    lcd_write4(value & 0xF0, mode);
    lcd_write4((uint8_t)((value << 4) & 0xF0), mode);
}

static void lcd_command(uint8_t cmd)
{
    lcd_send(cmd, 0);
}

static void lcd_data(uint8_t data)
{
    lcd_send(data, LCD_RS);
}

void lcd_init(void)
{
    delay_ms(50);

    /* Инициализация HD44780 в 4-битном режиме. */
    lcd_write4(0x30, 0);
    delay_ms(5);
    lcd_write4(0x30, 0);
    delay_ms(1);
    lcd_write4(0x30, 0);
    delay_ms(1);
    lcd_write4(0x20, 0);
    delay_ms(1);

    lcd_command(0x28); /* 4 бита, 2 строки, шрифт 5x8 */
    lcd_command(0x0C); /* дисплей вкл, курсор выкл */
    lcd_command(0x06); /* автоинкремент курсора */
    lcd_command(0x01); /* очистка */
    delay_ms(2);
}

void lcd_clear(void)
{
    lcd_command(0x01);
    delay_ms(2);
}

void lcd_set_cursor(uint8_t col, uint8_t row)
{
    static const uint8_t row_offsets[] = {0x00, 0x40};
    lcd_command((uint8_t)(0x80 | (col + row_offsets[row & 1])));
}

void lcd_print(const char *str)
{
    while (*str) {
        lcd_data((uint8_t)*str++);
    }
}
