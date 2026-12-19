/*
htop - linux/GPUStatsMeter.c
(C) 2026 htop dev team
Released under the GNU GPLv2+, see the COPYING file
in the source distribution for its full text.
*/

#include "config.h" // IWYU pragma: keep

#include "linux/GPUStatsMeter.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>

#include "CRT.h"
#include "Macros.h"
#include "Meter.h"
#include "Object.h"
#include "RichString.h"
#include "XUtils.h"
#include "linux/GPUDevice.h"
#include "linux/LinuxMachine.h"


static GPUDevice* GPUStatsMeter_devices(const Meter* this) {
   /* the device list is a cache of sysfs state owned by the machine */
   LinuxMachine* lhost = (LinuxMachine*) (uintptr_t) this->host;
   GPUDevice_scan(lhost);
   return lhost->gpuDevices;
}

static bool GPUStatsMeter_hasStats(const GPUDevice* dev) {
   return dev->freqMHz >= 0 || !isnan(dev->tempC) || !isnan(dev->powerW) || dev->fanRPM >= 0;
}

static void GPUStatsMeter_updateValues(Meter* this) {
   char* buffer = this->txtBuffer;
   size_t size = sizeof(this->txtBuffer);
   bool first = true;

   buffer[0] = '\0';

   for (const GPUDevice* dev = GPUStatsMeter_devices(this); dev; dev = dev->next) {
      if (!GPUStatsMeter_hasStats(dev))
         continue;

      int written = xSnprintf(buffer, size, "%s%s", first ? "" : " | ", dev->driver);
      METER_BUFFER_CHECK(buffer, size, written);
      first = false;

      if (dev->freqMHz >= 0) {
         written = xSnprintf(buffer, size, " %dMHz", dev->freqMHz);
         METER_BUFFER_CHECK(buffer, size, written);
      }
      if (!isnan(dev->tempC)) {
         written = xSnprintf(buffer, size, " %.0f%sC", dev->tempC, CRT_degreeSign);
         METER_BUFFER_CHECK(buffer, size, written);
      }
      if (!isnan(dev->powerW)) {
         written = xSnprintf(buffer, size, " %.1fW", dev->powerW);
         METER_BUFFER_CHECK(buffer, size, written);
      }
      if (dev->fanRPM >= 0) {
         written = xSnprintf(buffer, size, " %dRPM", dev->fanRPM);
         METER_BUFFER_CHECK(buffer, size, written);
      }
   }

   if (first)
      xSnprintf(buffer, size, "N/A");
}

static void GPUStatsMeter_display(const Object* cast, RichString* out) {
   const Meter* this = (const Meter*)cast;
   char buffer[32];
   bool first = true;

   for (const GPUDevice* dev = ((LinuxMachine*) (uintptr_t) this->host)->gpuDevices; dev; dev = dev->next) {
      if (!GPUStatsMeter_hasStats(dev))
         continue;

      if (!first)
         RichString_appendAscii(out, CRT_colors[METER_TEXT], "  ");
      first = false;

      RichString_appendWide(out, CRT_colors[METER_TEXT], dev->driver);
      RichString_appendAscii(out, CRT_colors[METER_TEXT], ":");

      if (dev->freqMHz >= 0) {
         xSnprintf(buffer, sizeof(buffer), " %d", dev->freqMHz);
         RichString_appendAscii(out, CRT_colors[METER_VALUE], buffer);
         RichString_appendAscii(out, CRT_colors[METER_TEXT], "MHz");
      }
      if (!isnan(dev->tempC)) {
         xSnprintf(buffer, sizeof(buffer), " %.0f", dev->tempC);
         RichString_appendAscii(out, CRT_colors[dev->tempC >= 90.0 ? METER_VALUE_ERROR : dev->tempC >= 75.0 ? METER_VALUE_WARN : METER_VALUE], buffer);
         RichString_appendWide(out, CRT_colors[METER_TEXT], CRT_degreeSign);
         RichString_appendAscii(out, CRT_colors[METER_TEXT], "C");
      }
      if (!isnan(dev->powerW)) {
         xSnprintf(buffer, sizeof(buffer), " %.1f", dev->powerW);
         RichString_appendAscii(out, CRT_colors[METER_VALUE], buffer);
         RichString_appendAscii(out, CRT_colors[METER_TEXT], "W");
      }
      if (dev->fanRPM >= 0) {
         xSnprintf(buffer, sizeof(buffer), " %d", dev->fanRPM);
         RichString_appendAscii(out, CRT_colors[METER_VALUE], buffer);
         RichString_appendAscii(out, CRT_colors[METER_TEXT], "RPM");
      }
   }

   if (first)
      RichString_appendAscii(out, CRT_colors[METER_VALUE_NOTICE], "N/A");
}

const MeterClass GPUStatsMeter_class = {
   .super = {
      .extends = Class(Meter),
      .delete = Meter_delete,
      .display = GPUStatsMeter_display,
   },
   .updateValues = GPUStatsMeter_updateValues,
   .defaultMode = TEXT_METERMODE,
   .supportedModes = (1 << TEXT_METERMODE),
   .maxItems = 0,
   .total = 0.0,
   .name = "GPUStats",
   .uiName = "GPU frequency/temperature/power",
   .description = "GPU clock, temperature, power draw and fan speed",
   .caption = "GPU stats: "
};


static const int GPUMemoryMeter_attributes[] = {
   MEMORY_1,
};

/* true if the used value is only the sum over the processes htop could read */
static bool GPUMemoryMeter_estimated;

static void GPUMemoryMeter_updateValues(Meter* this) {
   double total = 0.0;
   double used = 0.0;
   bool known = false;

   GPUMemoryMeter_estimated = false;

   for (const GPUDevice* dev = GPUStatsMeter_devices(this); dev; dev = dev->next) {
      if (dev->vramUsedKnown) {
         used += dev->vramUsed / 1024.0;
         known = true;
      } else if (dev->fdinfoVram > 0) {
         used += dev->fdinfoVram / 1024.0;
         GPUMemoryMeter_estimated = true;
         known = true;
      }
      total += dev->vramTotal / 1024.0;
   }

   this->total = total > 0.0 ? total : used;
   this->values[0] = known ? used : NAN;

   char* buffer = this->txtBuffer;
   size_t size = sizeof(this->txtBuffer);

   if (!known && total <= 0.0) {
      xSnprintf(buffer, size, "N/A");
      return;
   }

   if (GPUMemoryMeter_estimated)
      METER_BUFFER_APPEND_CHR(buffer, size, '~');

   int written = Meter_humanUnit(buffer, known ? used : 0.0, size);
   METER_BUFFER_CHECK(buffer, size, written);

   if (total > 0.0) {
      METER_BUFFER_APPEND_CHR(buffer, size, '/');
      Meter_humanUnit(buffer, total, size);
   }
}

static void GPUMemoryMeter_display(const Object* cast, RichString* out) {
   const Meter* this = (const Meter*)cast;
   char buffer[50];

   RichString_writeAscii(out, CRT_colors[METER_TEXT], ":");

   if (isnan(this->values[0]) && this->total <= 0.0) {
      RichString_appendAscii(out, CRT_colors[METER_VALUE_NOTICE], "N/A");
      return;
   }

   if (this->total > 0.0) {
      Meter_humanUnit(buffer, this->total, sizeof(buffer));
      RichString_appendAscii(out, CRT_colors[METER_VALUE], buffer);
   }

   RichString_appendAscii(out, CRT_colors[METER_TEXT], GPUMemoryMeter_estimated ? " used(est.):" : " used:");
   if (isnan(this->values[0])) {
      RichString_appendAscii(out, CRT_colors[METER_VALUE_NOTICE], "N/A");
   } else {
      Meter_humanUnit(buffer, this->values[0], sizeof(buffer));
      RichString_appendAscii(out, CRT_colors[MEMORY_1], buffer);
   }
}

const MeterClass GPUMemoryMeter_class = {
   .super = {
      .extends = Class(Meter),
      .delete = Meter_delete,
      .display = GPUMemoryMeter_display,
   },
   .updateValues = GPUMemoryMeter_updateValues,
   .defaultMode = BAR_METERMODE,
   .supportedModes = METERMODE_DEFAULT_SUPPORTED,
   .maxItems = ARRAYSIZE(GPUMemoryMeter_attributes),
   .isPercentChart = true,
   .total = 100.0,
   .attributes = GPUMemoryMeter_attributes,
   .name = "GPUMemory",
   .uiName = "GPU memory (VRAM)",
   .description = "GPU device memory used/total",
   .caption = "VRM"
};
