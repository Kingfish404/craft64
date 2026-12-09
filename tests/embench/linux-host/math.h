#ifndef C64_EMBENCH_MATH_H
#define C64_EMBENCH_MATH_H
long c64_floor_sqrt(long value);
#define sqrt(x) c64_floor_sqrt((long)(x))
#endif
