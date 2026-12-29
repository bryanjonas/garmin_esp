#pragma once

#include <stdbool.h>
#include <stdint.h>

/* TCA8418 raw key numbers. Returns 0 when there is no press event. */
bool keyboard_init(void);
uint8_t keyboard_next_press(void);
uint8_t keyboard_last_event(void);
uint32_t keyboard_read_errors(void);
