#ifndef C64_BASE_INTERRUPT_H
#define C64_BASE_INTERRUPT_H

void c64_interrupt_set(void);
bool c64_interrupt_pending(void);
void c64_interrupt_clear(void);

#endif
