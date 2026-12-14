#ifndef I2C_LCD_H
#define I2C_LCD_H

#include <stdint.h>

/* Устанавливает 7-битный I2C-адрес переходника PCF8574 перед lcd_init() */
void lcd_set_address(uint8_t addr);

void lcd_init(void);
void lcd_clear(void);
void lcd_set_cursor(uint8_t col, uint8_t row);
void lcd_print(const char *str);

#endif /* I2C_LCD_H */
