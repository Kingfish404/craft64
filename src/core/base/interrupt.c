#include "core/base/interrupt.h"
#include <signal.h>
#include <stdatomic.h>
#include <threads.h>

/* Set by the interrupting signal on its own thread and consumed by the run
	loop of that thread, so a signal-safe flag suffices. */
static thread_local volatile sig_atomic_t interrupted;

void c64_interrupt_set(void) {
	interrupted = 1;
}

bool c64_interrupt_pending(void) {
	atomic_signal_fence(memory_order_seq_cst);
	return interrupted != 0;
}

void c64_interrupt_clear(void) {
	interrupted = 0;
	atomic_signal_fence(memory_order_seq_cst);
}
