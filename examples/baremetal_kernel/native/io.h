#ifndef QUDS_KERNEL_IO_H
#define QUDS_KERNEL_IO_H

#include <stdint.h>

void k_outb(uint16_t port, uint8_t val);
uint8_t k_inb(uint16_t port);
void k_halt(void);

#endif
