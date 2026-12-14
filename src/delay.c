#include <libopencm3/cm3/systick.h>
#include <libopencm3/stm32/rcc.h>
#include "delay.h"

static volatile uint32_t system_millis = 0;

void sys_tick_handler(void)
{
    system_millis++;
}

void delay_setup(void)
{
    systick_set_frequency(1000, rcc_ahb_frequency);
    systick_counter_enable();
    systick_interrupt_enable();
}

void delay_ms(uint32_t ms)
{
    uint32_t start = system_millis;
    while ((system_millis - start) < ms) {}
}

uint32_t millis(void)
{
    return system_millis;
}

/* Приближённая задержка для ЖКИ при 168 МГц. */
void delay_us(uint32_t us)
{
    volatile uint32_t count = us * 42;
    while (count--) {}
}
