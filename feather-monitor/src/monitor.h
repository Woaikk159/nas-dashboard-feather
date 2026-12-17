#pragma once

#include <windows.h>

#define FM_MAX_CORES 64
#define FM_MAX_VOLUMES 6
#define FM_HIST_LEN 90

typedef struct {
    BOOL present;
    wchar_t name[128];
    double util;                         /* 0..100 */
    unsigned long long mem_used;
    unsigned long long mem_total;
    BOOL has_mem;
} FmGpuInfo;

typedef struct {
    wchar_t letter;
    wchar_t label[64];
    unsigned long long total;
    unsigned long long used;
} FmVolume;

typedef struct {
    double cpu_total;                    /* 0..100 */
    double cpu_cores[FM_MAX_CORES];      /* 0..100 per logical processor */
    int cpu_core_count;                  /* physical cores */
    int cpu_thread_count;                /* logical processors reported by Windows */
    int cpu_sampled_cores;               /* per-core samples available (<= 64) */
    double cpu_mhz;
    wchar_t cpu_name[128];

    FmGpuInfo gpu;

    double mem_percent;
    unsigned long long mem_total;
    unsigned long long mem_used;
    unsigned long long mem_avail;

    BOOL net_ok;
    wchar_t net_name[96];
    double net_down;                     /* bytes / s */
    double net_up;                       /* bytes / s */

    BOOL disk_ok;
    double disk_read;                    /* bytes / s */
    double disk_write;                   /* bytes / s */
    double disk_active;                  /* 0..100 */

    int volume_count;
    FmVolume volumes[FM_MAX_VOLUMES];

    unsigned long long uptime_ms;

    double self_ws_mb;
    double self_private_mb;
    double self_cpu_pct;                 /* normalised over all logical CPUs */

    /* Oldest -> newest samples live at [FM_HIST_LEN - hist_count .. FM_HIST_LEN - 1] */
    float hist_cpu[FM_HIST_LEN];
    float hist_down[FM_HIST_LEN];
    float hist_up[FM_HIST_LEN];
    int hist_count;
} FmSnapshot;

typedef struct FmMonitor FmMonitor;

FmMonitor *fm_monitor_create(void);
void fm_monitor_destroy(FmMonitor *m);
void fm_monitor_reset_baseline(FmMonitor *m);
void fm_monitor_sample(FmMonitor *m, FmSnapshot *out);
