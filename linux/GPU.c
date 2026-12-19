/*
htop - GPU.c
(C) 2023 htop dev team
Released under the GNU GPLv2+, see the COPYING file
in the source distribution for its full text.
*/

#include "config.h" // IWYU pragma: keep

#include "linux/GPU.h"

#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <sys/types.h>

#include "generic/gettime.h"
#include "linux/Compat.h"
#include "linux/GPUDevice.h"
#include "linux/LinuxMachine.h"


typedef unsigned long long int ClientID;
#define INVALID_CLIENT_ID ((ClientID)-1)

/* maximum number of engines tracked per DRM client */
#define MAX_SECTION_ENGINES 16

typedef struct ClientInfo_ {
   char* pdev;
   ClientID id;
   struct ClientInfo_* next;
} ClientInfo;

typedef struct SectionEngine_ {
   const char* name;                /* points into the fdinfo read buffer */
   size_t len;
   unsigned long long int ns;       /* drm-engine-<name>: busy time in nano seconds */
   unsigned long long int cycles;   /* drm-cycles-<name>: busy GPU timestamp ticks */
   bool hasNs;
   bool hasCycles;
} SectionEngine;

/* Everything reported for one DRM client (one drm-client-id block of an fdinfo file) */
typedef struct Section_ {
   ClientID clientId;
   char* pdev;
   SectionEngine engines[MAX_SECTION_ENGINES];
   size_t nEngines;
   unsigned long long int totalCycles;  /* drm-total-cycles-<name>: the GPU timestamp */
   bool hasTotalCycles;
   unsigned long long int resident;     /* drm-resident-<region>, summed over regions, bytes */
   unsigned long long int residentVram; /* drm-resident-<vram region>, bytes */
   unsigned long long int legacyMem;    /* drm-memory-<region>, older amdgpu, bytes */
   unsigned long long int legacyVram;
   bool hasResident;
} Section;

typedef struct ProcessGPUData_ {
   unsigned long long int gpuTime;
   unsigned long long int mem;
   unsigned long long int vram;
   GPUDevice* vramDev;
   bool clockPending;   /* cycles were reported, but the timestamp frequency is not known yet */
} ProcessGPUData;

static bool is_duplicate_client(const ClientInfo* parsed, ClientID id, const char* pdev) {
   for (; parsed; parsed = parsed->next) {
      if (id == parsed->id && String_eq_nullable(pdev, parsed->pdev)) {
         return true;
      }
   }

   return false;
}

static void update_machine_gpu(LinuxProcessTable* lpt, unsigned long long int time, const char* engine, size_t engine_len) {
   Machine* host = lpt->super.super.host;
   LinuxMachine* lhost = (LinuxMachine*) host;
   GPUEngineData** engineData = &lhost->gpuEngineData;

   while (*engineData) {
      if (strncmp((*engineData)->key, engine, engine_len) == 0 && (*engineData)->key[engine_len] == '\0')
         break;

      engineData = &((*engineData)->next);
   }

   if (!*engineData) {
      GPUEngineData* newData = xMalloc(sizeof(*newData));
      *newData = (GPUEngineData) {
         .prevTime = 0,
         .curTime  = 0,
         .key      = xStrndup(engine, engine_len),
         .next     = NULL,
      };

      *engineData = newData;
   }

   (*engineData)->curTime += time;
   lhost->curGpuTime += time;
}

/*
 * Drivers like Intel xe report engine usage in GPU timestamp ticks
 * (drm-cycles / drm-total-cycles) instead of nano seconds. To fit them into
 * the nano second based accounting, estimate the timestamp frequency of each
 * device from how fast drm-total-cycles advances against the monotonic clock.
 *
 * The frequency is fixed after the first estimate: converting cumulative
 * counters with a changing factor would show up as bogus usage spikes.
 * Timestamp clocks run at one of a few well-known reference frequencies,
 * so the estimate is snapped to the closest of those.
 * Returns 0 while there is not enough data yet.
 */
static double gpu_clock_snap(double hz) {
   static const double known[] = { 12.5e6, 19.2e6, 24e6, 25e6, 38.4e6, 50e6, 100e6 };

   for (size_t i = 0; i < ARRAYSIZE(known); i++)
      if (fabs(hz - known[i]) <= known[i] * 0.03)
         return known[i];

   return hz;
}

static double gpu_clock_hz(LinuxMachine* lhost, const char* pdev, unsigned long long int timestamp) {
   GPUClockData** clock = &lhost->gpuClockData;

   while (*clock && !String_eq_nullable((*clock)->pdev, pdev))
      clock = &(*clock)->next;

   if (*clock && (*clock)->hz > 0.0)
      return (*clock)->hz;

   uint64_t nowMs;
   Generic_gettime_monotonic(&nowMs);

   if (!*clock) {
      GPUClockData* data = xMalloc(sizeof(*data));
      *data = (GPUClockData) {
         .pdev = pdev ? xStrdup(pdev) : NULL,
         .refTimestamp = timestamp,
         .refMs = nowMs,
         .hz = 0.0,
         .next = NULL,
      };
      *clock = data;
      return 0.0;
   }

   GPUClockData* data = *clock;
   if (timestamp < data->refTimestamp) {
      /* counter reset, e.g. device reset or suspend: start over */
      data->refTimestamp = timestamp;
      data->refMs = nowMs;
      return 0.0;
   }

   /* require at least one second of observation for a usable estimate */
   if (nowMs - data->refMs >= 1000 && timestamp > data->refTimestamp) {
      data->hz = gpu_clock_snap((double)(timestamp - data->refTimestamp) * 1000.0 / (double)(nowMs - data->refMs));
      /* the whole history of this device's clients shows up at once in this scan */
      lhost->gpuClockWarmup = true;
   }

   return data->hz;
}

static void section_reset(Section* s) {
   free(s->pdev);
   *s = (Section) { .clientId = INVALID_CLIENT_ID };
}

static SectionEngine* section_engine(Section* s, const char* name, size_t len) {
   for (size_t i = 0; i < s->nEngines; i++)
      if (s->engines[i].len == len && strncmp(s->engines[i].name, name, len) == 0)
         return &s->engines[i];

   if (s->nEngines >= MAX_SECTION_ENGINES)
      return NULL;

   SectionEngine* e = &s->engines[s->nEngines++];
   *e = (SectionEngine) { .name = name, .len = len };
   return e;
}

/* Parse "<uint> [KiB|MiB]" into bytes */
static bool parse_memory(const char* value, unsigned long long int* bytes) {
   char* endptr;
   errno = 0;
   unsigned long long int v = strtoull(value, &endptr, 10);
   if (errno || endptr == value)
      return false;

   while (isspace((unsigned char)*endptr))
      endptr++;

   if (String_startsWith(endptr, "KiB"))
      v *= 1024ULL;
   else if (String_startsWith(endptr, "MiB"))
      v *= 1024ULL * 1024ULL;
   else if (String_startsWith(endptr, "GiB"))
      v *= 1024ULL * 1024ULL * 1024ULL;

   *bytes = v;
   return true;
}

static bool is_vram_region(const char* region) {
   /* "vram0" on xe and amdgpu, "local0" on i915 */
   return String_startsWith(region, "vram") || String_startsWith(region, "local");
}

/* Account a finished section if it belongs to a client not seen yet in this process */
static void section_commit(LinuxProcessTable* lpt, Section* s, ClientInfo** parsed_ids, ProcessGPUData* out) {
   LinuxMachine* lhost = (LinuxMachine*) lpt->super.super.host;

   if (s->clientId == INVALID_CLIENT_ID || is_duplicate_client(*parsed_ids, s->clientId, s->pdev)) {
      section_reset(s);
      return;
   }

   ClientInfo* new = xMalloc(sizeof(*new));
   *new = (ClientInfo) {
      .id = s->clientId,
      .pdev = s->pdev,
      .next = *parsed_ids,
   };
   s->pdev = NULL;
   *parsed_ids = new;

   bool anyNs = false;
   for (size_t i = 0; i < s->nEngines; i++)
      anyNs |= s->engines[i].hasNs;

   double hz = 0.0;
   if (!anyNs && s->hasTotalCycles)
      hz = gpu_clock_hz(lhost, new->pdev, s->totalCycles);

   for (size_t i = 0; i < s->nEngines; i++) {
      const SectionEngine* e = &s->engines[i];
      unsigned long long int ns;

      if (e->hasNs) {
         ns = e->ns;
      } else if (!anyNs && e->hasCycles && s->hasTotalCycles) {
         /* drm-cycles is only in timestamp units when drm-total-cycles is reported as well */
         if (hz <= 0.0) {
            out->clockPending = true;
            continue;
         }
         ns = (unsigned long long int)((double)e->cycles * 1e9 / hz);
      } else {
         continue;
      }

      out->gpuTime += ns;
      update_machine_gpu(lpt, ns, e->name, e->len);
   }

   unsigned long long int mem = s->hasResident ? s->resident : s->legacyMem;
   unsigned long long int vram = s->hasResident ? s->residentVram : s->legacyVram;
   out->mem += mem;

   if (vram > 0) {
      GPUDevice* dev = GPUDevice_find(lhost, new->pdev);
      /* a process using several GPUs gets its VRAM attributed to the one it uses most */
      if (!out->vramDev || vram > out->vram) {
         out->vram = vram;
         out->vramDev = dev;
      }
      if (dev)
         dev->fdinfoVram += vram;
   }

   section_reset(s);
}

static void parse_line(Section* s, const char* line, LinuxProcessTable* lpt, ClientInfo** parsed_ids, ProcessGPUData* out) {
   if (!String_startsWith(line, "drm-"))
      return;
   line += strlen("drm-");

   const char* delim = strchr(line, ':');
   if (!delim)
      return;
   const char* value = delim + 1;

   if (String_startsWith(line, "client-id:")) {
      /* a new client starts: account the previous one */
      section_commit(lpt, s, parsed_ids, out);

      char* endptr;
      errno = 0;
      s->clientId = strtoull(value, &endptr, 10);
      if (errno || *endptr != '\0')
         s->clientId = INVALID_CLIENT_ID;
   } else if (String_startsWith(line, "pdev:")) {
      while (isspace((unsigned char)*value))
         value++;

      assert(!s->pdev || String_eq(s->pdev, value));
      if (!s->pdev)
         s->pdev = xStrdup(value);
   } else if (String_startsWith(line, "engine-")) {
      const char* name = line + strlen("engine-");

      if (String_startsWith(name, "capacity-"))
         return;

      char* endptr;
      errno = 0;
      unsigned long long int v = strtoull(value, &endptr, 10);
      if (errno == 0 && String_startsWith(endptr, " ns")) {
         SectionEngine* e = section_engine(s, name, delim - name);
         if (e) {
            e->ns = v;
            e->hasNs = true;
         }
      }
   } else if (String_startsWith(line, "total-cycles-")) {
      char* endptr;
      errno = 0;
      unsigned long long int v = strtoull(value, &endptr, 10);
      if (errno == 0 && endptr != value) {
         if (!s->hasTotalCycles || v > s->totalCycles)
            s->totalCycles = v;
         s->hasTotalCycles = true;
      }
   } else if (String_startsWith(line, "cycles-")) {
      const char* name = line + strlen("cycles-");
      char* endptr;
      errno = 0;
      unsigned long long int v = strtoull(value, &endptr, 10);
      if (errno == 0 && endptr != value) {
         SectionEngine* e = section_engine(s, name, delim - name);
         if (e) {
            e->cycles = v;
            e->hasCycles = true;
         }
      }
   } else if (String_startsWith(line, "resident-")) {
      unsigned long long int bytes;
      if (parse_memory(value, &bytes)) {
         char region[32];
         String_safeStrncpy(region, line + strlen("resident-"), MINIMUM(sizeof(region), (size_t)(delim - line - strlen("resident-")) + 1));
         s->resident += bytes;
         if (is_vram_region(region))
            s->residentVram += bytes;
         s->hasResident = true;
      }
   } else if (String_startsWith(line, "memory-")) {
      unsigned long long int bytes;
      if (parse_memory(value, &bytes)) {
         char region[32];
         String_safeStrncpy(region, line + strlen("memory-"), MINIMUM(sizeof(region), (size_t)(delim - line - strlen("memory-")) + 1));
         s->legacyMem += bytes;
         if (is_vram_region(region))
            s->legacyVram += bytes;
      }
   }
}

/*
 * Documentation reference:
 * https://www.kernel.org/doc/html/latest/gpu/drm-usage-stats.html
 */
void GPU_readProcessData(LinuxProcessTable* lpt, LinuxProcess* lp, openat_arg_t procFd) {
   const Machine* host = lp->super.super.host;
   int fdinfoFd = -1;
   DIR* fdinfoDir = NULL;
   ClientInfo* parsed_ids = NULL;
   ProcessGPUData data = { 0 };
   uint64_t lastScanMs = lp->gpu_activityMs;

   /* check only if active in last check or last scan was more than 5s ago */
   if (lastScanMs != 0 && host->monotonicMs - lastScanMs < 5000) {
      lp->gpu_percent = 0.0F;
      /* memory is kept from the last scan, keep it counted for the device */
      if (lp->gpu_vram_dev)
         lp->gpu_vram_dev->fdinfoVram += lp->gpu_vram;
      return;
   }
   lp->gpu_activityMs = host->monotonicMs;

   fdinfoFd = Compat_openat(procFd, "fdinfo", O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
   if (fdinfoFd == -1)
      goto out;

   fdinfoDir = fdopendir(fdinfoFd);
   if (!fdinfoDir)
      goto out;
   fdinfoFd = -1;

#ifndef HAVE_OPENAT
   char fdinfoPathBuf[32];
   xSnprintf(fdinfoPathBuf, sizeof(fdinfoPathBuf), PROCDIR "/%u/fdinfo", Process_getPid(&lp->super));
#endif

   while (true) {
      const struct dirent* entry = readdir(fdinfoDir);
      if (!entry)
         break;
      const char* ename = entry->d_name;

      if (ename[0] == '.' && (ename[1] == '\0' || (ename[1] == '.' && ename[2] == '\0')))
         continue;

      char buffer[4096];
#ifdef HAVE_OPENAT
      ssize_t ret = Compat_readfileat(dirfd(fdinfoDir), ename, buffer, sizeof(buffer));
#else
      ssize_t ret = Compat_readfileat(fdinfoPathBuf, ename, buffer, sizeof(buffer));
#endif
      /* eventfd information can be huge */
      if (ret <= 0 || (size_t)ret >= sizeof(buffer) - 1)
         continue;

      /* cheap check to skip the vast majority of non-DRM file descriptors */
      if (!strstr(buffer, "drm-client-id:"))
         continue;

      Section section = { .clientId = INVALID_CLIENT_ID };

      char* buf = buffer;
      const char* line;
      while ((line = strsep(&buf, "\n")) != NULL)
         parse_line(&section, line, lpt, &parsed_ids, &data);

      section_commit(lpt, &section, &parsed_ids, &data);
   } /* finished parsing fdinfo entries */

   if (data.gpuTime > 0 && lp->gpu_clock_pending && !data.clockPending) {
      /* first scan with a known timestamp clock: gpu_time jumps to the full history, use it as the baseline only */
      lp->gpu_percent = 0.0F;
      lp->gpu_activityMs = 0;
   } else if (data.gpuTime > 0) {
      unsigned long long int gputimeDelta;
      uint64_t monotonicTimeDelta;

      gputimeDelta = saturatingSub(data.gpuTime, lp->gpu_time);
      /* lp->gpu_time is from the last scan, which may be several refreshes ago if the process was idle */
      monotonicTimeDelta = host->monotonicMs - (lastScanMs ? lastScanMs : host->prevMonotonicMs);
      lp->gpu_percent = monotonicTimeDelta ? 100.0F * gputimeDelta / (1000 * 1000) / monotonicTimeDelta : 0.0F;

      lp->gpu_activityMs = 0;
   } else
      lp->gpu_percent = 0.0F;

out:

   lp->gpu_time = data.gpuTime;
   lp->gpu_clock_pending = data.clockPending;
   lp->gpu_mem = data.mem;
   lp->gpu_vram = data.vram;
   lp->gpu_vram_dev = data.vramDev;

   while (parsed_ids) {
      ClientInfo* next = parsed_ids->next;
      free(parsed_ids->pdev);
      free(parsed_ids);
      parsed_ids = next;
   }

   if (fdinfoDir)
      closedir(fdinfoDir);
   if (fdinfoFd != -1)
      close(fdinfoFd);
}
