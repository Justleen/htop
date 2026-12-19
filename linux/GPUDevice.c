/*
htop - linux/GPUDevice.c
(C) 2026 htop dev team
Released under the GNU GPLv2+, see the COPYING file
in the source distribution for its full text.
*/

#include "config.h" // IWYU pragma: keep

#include "linux/GPUDevice.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "Macros.h"
#include "XUtils.h"
#include "generic/gettime.h"
#include "linux/Compat.h"


/*
 * Minimal copies of the stable DRM uAPI needed to query device memory,
 * so that building htop does not depend on the kernel headers being installed.
 * See include/uapi/drm/xe_drm.h and include/uapi/drm/i915_drm.h in the Linux sources.
 */
#define HTOP_DRM_IOCTL_BASE 'd'
#define HTOP_DRM_COMMAND_BASE 0x40

struct htop_drm_xe_device_query {
   uint64_t extensions;
   uint32_t query;
   uint32_t size;
   uint64_t data;
   uint64_t reserved[2];
};

struct htop_drm_xe_mem_region {
   uint16_t mem_class;
   uint16_t instance;
   uint32_t min_page_size;
   uint64_t total_size;
   uint64_t used;
   uint64_t cpu_visible_size;
   uint64_t cpu_visible_used;
   uint64_t reserved[6];
};

struct htop_drm_xe_query_mem_regions {
   uint32_t num_mem_regions;
   uint32_t pad;
   struct htop_drm_xe_mem_region mem_regions[];
};

#define HTOP_DRM_XE_DEVICE_QUERY_MEM_REGIONS 1
#define HTOP_DRM_XE_MEM_REGION_CLASS_VRAM 1
#define HTOP_DRM_IOCTL_XE_DEVICE_QUERY _IOWR(HTOP_DRM_IOCTL_BASE, HTOP_DRM_COMMAND_BASE + 0x00, struct htop_drm_xe_device_query)

struct htop_drm_i915_query_item {
   uint64_t query_id;
   int32_t length;
   uint32_t flags;
   uint64_t data_ptr;
};

struct htop_drm_i915_query {
   uint32_t num_items;
   uint32_t flags;
   uint64_t items_ptr;
};

struct htop_drm_i915_memory_region_info {
   uint16_t memory_class;
   uint16_t memory_instance;
   uint32_t rsvd0;
   uint64_t probed_size;
   uint64_t unallocated_size;
   uint64_t rsvd1[8];
};

struct htop_drm_i915_query_memory_regions {
   uint32_t num_regions;
   uint32_t rsvd[3];
   struct htop_drm_i915_memory_region_info regions[];
};

#define HTOP_DRM_I915_QUERY_MEMORY_REGIONS 4
#define HTOP_I915_MEMORY_CLASS_DEVICE 1
#define HTOP_DRM_IOCTL_I915_QUERY _IOWR(HTOP_DRM_IOCTL_BASE, HTOP_DRM_COMMAND_BASE + 0x39, struct htop_drm_i915_query)


static bool readULL(const char* path, unsigned long long int* value) {
   char buffer[64];
   ssize_t r = Compat_readfile(path, buffer, sizeof(buffer));
   if (r <= 0)
      return false;

   char* end;
   unsigned long long int v = strtoull(buffer, &end, 10);
   if (end == buffer)
      return false;

   *value = v;
   return true;
}

static bool readLL(const char* path, long long int* value) {
   char buffer[64];
   ssize_t r = Compat_readfile(path, buffer, sizeof(buffer));
   if (r <= 0)
      return false;

   char* end;
   long long int v = strtoll(buffer, &end, 10);
   if (end == buffer)
      return false;

   *value = v;
   return true;
}

static bool readLabel(const char* path, char* buffer, size_t size) {
   ssize_t r = Compat_readfile(path, buffer, size);
   if (r <= 0)
      return false;

   char* nl = strchr(buffer, '\n');
   if (nl)
      *nl = '\0';
   return true;
}

static char* linkBasename(const char* path) {
   char target[4096];
   ssize_t r = readlink(path, target, sizeof(target) - 1);
   if (r <= 0)
      return NULL;
   target[r] = '\0';

   const char* base = strrchr(target, '/');
   return xStrdup(base ? base + 1 : target);
}

/* card0, card1, ... but not connectors like card0-DP-1 */
static bool isNodeName(const char* name, const char* prefix) {
   if (!String_startsWith(name, prefix))
      return false;

   const char* p = name + strlen(prefix);
   if (!*p)
      return false;

   for (; *p; p++)
      if (!isdigit((unsigned char)*p))
         return false;

   return true;
}

static int compareNodeNames(const char* a, const char* b) {
   size_t la = strlen(a);
   size_t lb = strlen(b);
   if (la != lb)
      return la < lb ? -1 : 1;
   return strcmp(a, b);
}

static char* findRenderNode(const char* pdev) {
   DIR* dir = opendir(SYSCLASSDRMDIR);
   if (!dir)
      return NULL;

   char* found = NULL;
   const struct dirent* entry;
   while ((entry = readdir(dir)) != NULL) {
      if (!isNodeName(entry->d_name, "renderD"))
         continue;

      char path[512];
      xSnprintf(path, sizeof(path), "%s/%s/device", SYSCLASSDRMDIR, entry->d_name);
      char* dev = linkBasename(path);
      bool match = dev && String_eq(dev, pdev);
      free(dev);

      if (match) {
         found = xStrdup(entry->d_name);
         break;
      }
   }

   closedir(dir);
   return found;
}

static void discover(LinuxMachine* lhost) {
   DIR* dir = opendir(SYSCLASSDRMDIR);
   if (!dir)
      return;

   const struct dirent* entry;
   while ((entry = readdir(dir)) != NULL) {
      if (!isNodeName(entry->d_name, "card"))
         continue;

      char path[512];
      xSnprintf(path, sizeof(path), "%s/%s/device", SYSCLASSDRMDIR, entry->d_name);
      char* pdev = linkBasename(path);
      if (!pdev)
         continue;

      xSnprintf(path, sizeof(path), "%s/%s/device/driver", SYSCLASSDRMDIR, entry->d_name);
      char* driver = linkBasename(path);

      GPUDevice* dev = xMalloc(sizeof(*dev));
      *dev = (GPUDevice) {
         .card = xStrdup(entry->d_name),
         .pdev = pdev,
         .driver = driver ? driver : xStrdup("unknown"),
         .render = findRenderNode(pdev),
         .renderFd = -1,
         .freqMHz = -1,
         .tempC = NAN,
         .powerW = NAN,
         .fanRPM = -1,
      };

      /* keep the list sorted by card number */
      GPUDevice** pos = &lhost->gpuDevices;
      while (*pos && compareNodeNames((*pos)->card, dev->card) < 0)
         pos = &(*pos)->next;
      dev->next = *pos;
      *pos = dev;
   }

   closedir(dir);
}

static int renderFd(GPUDevice* dev) {
   if (dev->renderFd == -1) {
      dev->renderFd = -2;
      if (dev->render) {
         char path[256];
         xSnprintf(path, sizeof(path), "%s/%s", DEVDRIDIR, dev->render);
         int fd = open(path, O_RDWR | O_CLOEXEC);
         if (fd >= 0)
            dev->renderFd = fd;
      }
   }
   return dev->renderFd;
}

static void scanXeMemory(GPUDevice* dev) {
   int fd = renderFd(dev);
   if (fd < 0)
      return;

   struct htop_drm_xe_device_query q = { .query = HTOP_DRM_XE_DEVICE_QUERY_MEM_REGIONS };
   if (ioctl(fd, HTOP_DRM_IOCTL_XE_DEVICE_QUERY, &q) != 0 || q.size < sizeof(struct htop_drm_xe_query_mem_regions))
      return;

   struct htop_drm_xe_query_mem_regions* regions = xCalloc(1, q.size);
   q.data = (uint64_t)(uintptr_t)regions;
   if (ioctl(fd, HTOP_DRM_IOCTL_XE_DEVICE_QUERY, &q) == 0) {
      size_t max = (q.size - sizeof(*regions)) / sizeof(regions->mem_regions[0]);
      unsigned long long int total = 0;
      unsigned long long int used = 0;
      for (size_t i = 0; i < regions->num_mem_regions && i < max; i++) {
         if (regions->mem_regions[i].mem_class != HTOP_DRM_XE_MEM_REGION_CLASS_VRAM)
            continue;
         total += regions->mem_regions[i].total_size;
         used += regions->mem_regions[i].used;
      }
      if (total > 0) {
         dev->vramTotal = total;
         dev->vramUsed = used;
         dev->vramUsedKnown = true;
      }
   }
   free(regions);
}

static void scanI915Memory(GPUDevice* dev) {
   int fd = renderFd(dev);
   if (fd < 0)
      return;

   struct htop_drm_i915_query_item item = { .query_id = HTOP_DRM_I915_QUERY_MEMORY_REGIONS };
   struct htop_drm_i915_query q = { .num_items = 1, .items_ptr = (uint64_t)(uintptr_t)&item };
   if (ioctl(fd, HTOP_DRM_IOCTL_I915_QUERY, &q) != 0 || item.length < (int32_t)sizeof(struct htop_drm_i915_query_memory_regions))
      return;

   size_t size = (size_t)item.length;
   struct htop_drm_i915_query_memory_regions* regions = xCalloc(1, size);
   item.data_ptr = (uint64_t)(uintptr_t)regions;
   if (ioctl(fd, HTOP_DRM_IOCTL_I915_QUERY, &q) == 0 && item.length > 0) {
      size_t max = (size - sizeof(*regions)) / sizeof(regions->regions[0]);
      unsigned long long int total = 0;
      unsigned long long int unallocated = 0;
      for (size_t i = 0; i < regions->num_regions && i < max; i++) {
         if (regions->regions[i].memory_class != HTOP_I915_MEMORY_CLASS_DEVICE)
            continue;
         total += regions->regions[i].probed_size;
         unallocated += regions->regions[i].unallocated_size;
      }
      if (total > 0) {
         dev->vramTotal = total;
         /* i915 reports the unallocated size only to CAP_PERFMON, otherwise it equals the probed size */
         dev->vramUsedKnown = unallocated < total;
         dev->vramUsed = dev->vramUsedKnown ? total - unallocated : 0;
      }
   }
   free(regions);
}

static void scanAmdgpuMemory(GPUDevice* dev) {
   char path[512];
   unsigned long long int v;

   xSnprintf(path, sizeof(path), "%s/%s/device/mem_info_vram_total", SYSCLASSDRMDIR, dev->card);
   if (readULL(path, &v))
      dev->vramTotal = v;

   xSnprintf(path, sizeof(path), "%s/%s/device/mem_info_vram_used", SYSCLASSDRMDIR, dev->card);
   if (readULL(path, &v)) {
      dev->vramUsed = v;
      dev->vramUsedKnown = true;
   }
}

static void scanFrequency(GPUDevice* dev) {
   char path[512];
   unsigned long long int v;

   dev->freqMHz = -1;

   if (String_eq(dev->driver, "xe")) {
      /* the primary GT of the first tile carries the render/compute engines */
      xSnprintf(path, sizeof(path), "%s/%s/device/tile0/gt0/freq0/act_freq", SYSCLASSDRMDIR, dev->card);
      if (readULL(path, &v))
         dev->freqMHz = (int)v;
   } else if (String_eq(dev->driver, "i915")) {
      xSnprintf(path, sizeof(path), "%s/%s/gt_act_freq_mhz", SYSCLASSDRMDIR, dev->card);
      if (readULL(path, &v))
         dev->freqMHz = (int)v;
   } else if (String_eq(dev->driver, "amdgpu")) {
      /* lines look like "1: 1800Mhz *", the active level is marked with '*' */
      char buffer[1024];
      xSnprintf(path, sizeof(path), "%s/%s/device/pp_dpm_sclk", SYSCLASSDRMDIR, dev->card);
      if (Compat_readfile(path, buffer, sizeof(buffer)) > 0) {
         char* buf = buffer;
         const char* line;
         while ((line = strsep(&buf, "\n")) != NULL) {
            if (!strchr(line, '*'))
               continue;
            const char* colon = strchr(line, ':');
            if (colon)
               dev->freqMHz = atoi(colon + 1);
            break;
         }
      }
   }
}

static char* findHwmon(const GPUDevice* dev) {
   char path[512];
   xSnprintf(path, sizeof(path), "%s/%s/device/hwmon", SYSCLASSDRMDIR, dev->card);

   DIR* dir = opendir(path);
   if (!dir)
      return NULL;

   char* found = NULL;
   const struct dirent* entry;
   while ((entry = readdir(dir)) != NULL) {
      if (isNodeName(entry->d_name, "hwmon")) {
         char full[600];
         xSnprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
         found = xStrdup(full);
         break;
      }
   }

   closedir(dir);
   return found;
}

/*
 * Find the index of a hwmon channel of the given type ("temp", "energy", ...)
 * preferring the first label in the list; falls back to the first channel with an input.
 */
static int findHwmonChannel(const char* hwmon, const char* type, const char* const* preferred) {
   char path[700];
   char label[64];
   int first = -1;
   int best = -1;
   size_t bestRank = SIZE_MAX;

   for (int i = 0; i <= 32; i++) {
      xSnprintf(path, sizeof(path), "%s/%s%d_input", hwmon, type, i);
      if (access(path, R_OK) != 0)
         continue;

      if (first < 0)
         first = i;

      xSnprintf(path, sizeof(path), "%s/%s%d_label", hwmon, type, i);
      if (!readLabel(path, label, sizeof(label)))
         continue;

      for (size_t r = 0; preferred && preferred[r] && r < bestRank; r++) {
         if (String_eq(label, preferred[r])) {
            best = i;
            bestRank = r;
            break;
         }
      }
   }

   return best >= 0 ? best : first;
}

static void scanHwmon(GPUDevice* dev, uint64_t nowMs) {
   dev->tempC = NAN;
   dev->powerW = NAN;
   dev->fanRPM = -1;

   char* hwmon = findHwmon(dev);
   if (!hwmon)
      return;

   char path[700];
   long long int sv;
   unsigned long long int uv;

   static const char* const tempLabels[] = { "edge", "pkg", "junction", NULL };
   int ch = findHwmonChannel(hwmon, "temp", tempLabels);
   if (ch >= 0) {
      xSnprintf(path, sizeof(path), "%s/temp%d_input", hwmon, ch);
      if (readLL(path, &sv))
         dev->tempC = sv / 1000.0;
   }

   /* instantaneous power (µW) as provided by amdgpu */
   static const char* const powerLabels[] = { "PPT", "card", "pkg", NULL };
   ch = findHwmonChannel(hwmon, "power", powerLabels);
   if (ch >= 0) {
      xSnprintf(path, sizeof(path), "%s/power%d_input", hwmon, ch);
      if (readULL(path, &uv))
         dev->powerW = uv / 1e6;
   } else {
      xSnprintf(path, sizeof(path), "%s/power1_average", hwmon);
      if (readULL(path, &uv))
         dev->powerW = uv / 1e6;
   }

   /* i915 and xe only expose an energy counter (µJ); derive the power from its rate */
   if (isnan(dev->powerW)) {
      static const char* const energyLabels[] = { "card", "pkg", NULL };
      ch = findHwmonChannel(hwmon, "energy", energyLabels);
      if (ch >= 0) {
         xSnprintf(path, sizeof(path), "%s/energy%d_input", hwmon, ch);
         if (readULL(path, &uv)) {
            if (dev->prevEnergyMs && nowMs > dev->prevEnergyMs && uv >= dev->prevEnergyUJ)
               dev->powerW = (double)(uv - dev->prevEnergyUJ) / 1000.0 / (double)(nowMs - dev->prevEnergyMs);
            dev->prevEnergyUJ = uv;
            dev->prevEnergyMs = nowMs;
         }
      }
   }

   ch = findHwmonChannel(hwmon, "fan", NULL);
   if (ch >= 0) {
      xSnprintf(path, sizeof(path), "%s/fan%d_input", hwmon, ch);
      if (readULL(path, &uv))
         dev->fanRPM = (int)uv;
   }

   free(hwmon);
}

void GPUDevice_scan(LinuxMachine* lhost) {
   static bool discovered = false;
   const Machine* host = &lhost->super;

   if (!discovered) {
      discover(lhost);
      discovered = true;
   }

   /* only rescan once per refresh, even with several meters asking */
   if (lhost->gpuDevicesScanMs != 0 && lhost->gpuDevicesScanMs == host->monotonicMs)
      return;
   lhost->gpuDevicesScanMs = host->monotonicMs;

   uint64_t nowMs;
   Generic_gettime_monotonic(&nowMs);

   for (GPUDevice* dev = lhost->gpuDevices; dev; dev = dev->next) {
      scanFrequency(dev);
      scanHwmon(dev, nowMs);

      if (String_eq(dev->driver, "xe"))
         scanXeMemory(dev);
      else if (String_eq(dev->driver, "i915"))
         scanI915Memory(dev);
      else if (String_eq(dev->driver, "amdgpu"))
         scanAmdgpuMemory(dev);
   }
}

GPUDevice* GPUDevice_find(LinuxMachine* lhost, const char* pdev) {
   if (!pdev)
      return NULL;

   for (GPUDevice* dev = lhost->gpuDevices; dev; dev = dev->next)
      if (String_eq(dev->pdev, pdev))
         return dev;

   return NULL;
}

void GPUDevice_freeAll(LinuxMachine* lhost) {
   GPUDevice* dev = lhost->gpuDevices;
   while (dev) {
      GPUDevice* next = dev->next;
      if (dev->renderFd >= 0)
         close(dev->renderFd);
      free(dev->card);
      free(dev->pdev);
      free(dev->driver);
      free(dev->render);
      free(dev);
      dev = next;
   }
   lhost->gpuDevices = NULL;
}
