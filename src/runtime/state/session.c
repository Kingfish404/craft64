#include "runtime/state/session.h"

void c64_clear_monitor(c64_engine *e) {
	c64_reservation_clear(&e->reservation);
}
