#ifndef HEADER_GPUStatsMeter
#define HEADER_GPUStatsMeter
/*
htop - linux/GPUStatsMeter.h
(C) 2026 htop dev team
Released under the GNU GPLv2+, see the COPYING file
in the source distribution for its full text.
*/

#include "Meter.h"


/* GPU frequency, temperature, power and fan speed */
extern const MeterClass GPUStatsMeter_class;

/* GPU device memory (VRAM) usage */
extern const MeterClass GPUMemoryMeter_class;

#endif /* HEADER_GPUStatsMeter */
