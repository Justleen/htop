#ifndef HEADER_GPUDevice
#define HEADER_GPUDevice
/*
htop - linux/GPUDevice.h
(C) 2026 htop dev team
Released under the GNU GPLv2+, see the COPYING file
in the source distribution for its full text.
*/

#include <stdbool.h>
#include <stdint.h>

#include "linux/LinuxMachine.h"


#ifndef SYSCLASSDRMDIR
#define SYSCLASSDRMDIR "/sys/class/drm"
#endif

#ifndef DEVDRIDIR
#define DEVDRIDIR "/dev/dri"
#endif

/* Per device information about a GPU, gathered from sysfs, hwmon and DRM ioctls */
typedef struct GPUDevice_ {
   char* card;                       /* DRM card name, e.g. "card1" */
   char* pdev;                       /* PCI address, e.g. "0000:03:00.0" */
   char* driver;                     /* kernel driver, e.g. "xe", "i915", "amdgpu" */
   char* render;                     /* DRM render node name, e.g. "renderD129", NULL if none */
   int renderFd;                     /* open render node, -1 if not opened, -2 if opening failed */

   unsigned long long int vramTotal; /* bytes, 0 if unknown */
   unsigned long long int vramUsed;  /* bytes, valid if vramUsedKnown */
   bool vramUsedKnown;
   unsigned long long int fdinfoVram; /* resident VRAM summed over the fdinfo of readable processes, bytes */

   int freqMHz;                      /* actual GPU frequency, -1 if unknown */
   double tempC;                     /* GPU (package/edge) temperature, NAN if unknown */
   double powerW;                    /* power draw, NAN if unknown */
   int fanRPM;                       /* fan speed, -1 if unknown */

   unsigned long long int prevEnergyUJ;  /* previous energy counter reading for power calculation */
   uint64_t prevEnergyMs;

   struct GPUDevice_* next;
} GPUDevice;

/* Refresh device information; cheap to call repeatedly, rescans at most once per refresh */
void GPUDevice_scan(LinuxMachine* lhost);

/* Find a device by PCI address, NULL if not known */
GPUDevice* GPUDevice_find(LinuxMachine* lhost, const char* pdev);

void GPUDevice_freeAll(LinuxMachine* lhost);

#endif /* HEADER_GPUDevice */
