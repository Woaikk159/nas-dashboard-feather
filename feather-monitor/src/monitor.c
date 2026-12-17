#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000000
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>

#include "monitor.h"

#ifndef PDH_CSTATUS_VALID_DATA
#define PDH_CSTATUS_VALID_DATA 0x00000000L
#endif
#ifndef PDH_CSTATUS_NEW_DATA
#define PDH_CSTATUS_NEW_DATA 0x00000001L
#endif

typedef LONG (NTAPI *FmNtQuerySystemInformation_t)(ULONG, PVOID, ULONG, PULONG);
typedef LONG (NTAPI *FmCallNtPowerInformation_t)(int, PVOID, ULONG, PVOID, ULONG);

typedef struct {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG InterruptCount;
} FmProcPerf;

typedef struct {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
} FmProcPower;

struct FmMonitor {
    /* CPU */
    BOOL have_cpu;
    ULARGE_INTEGER prev_idle, prev_kernel, prev_user;
    FmProcPerf prev_proc[FM_MAX_CORES];
    int prev_proc_count;
    double last_cpu_total;
    wchar_t cpu_name[128];
    int phys_cores;
    int logical_cpus;
    double base_mhz;
    FmNtQuerySystemInformation_t nt_query;
    FmCallNtPowerInformation_t nt_power;

    /* GPU: registry identity + PDH engine / dedicated-memory counters */
    wchar_t gpu_name[128];
    unsigned long long gpu_vram_total;
    BOOL gpu_has_static;
    PDH_HQUERY gpu_query;
    PDH_HCOUNTER gpu_util_c;
    PDH_HCOUNTER gpu_mem_c;
    BOOL gpu_pdh_ok;

    /* Disk throughput */
    PDH_HQUERY disk_query;
    PDH_HCOUNTER disk_read_c;
    PDH_HCOUNTER disk_write_c;
    PDH_HCOUNTER disk_active_c;
    BOOL disk_pdh_ok;

    /* Network */
    BOOL net_luid_valid;
    BOOL have_net;
    ULONG64 net_luid;
    ULONG64 net_prev_in, net_prev_out;
    ULONG64 net_prev_tick;
    wchar_t net_name[96];

    /* Volumes */
    int volume_count;
    FmVolume volumes[FM_MAX_VOLUMES];
    ULONG64 vol_refresh_tick;

    /* Self accounting */
    BOOL have_self;
    ULARGE_INTEGER self_prev_kernel, self_prev_user;
    LARGE_INTEGER self_prev_qpc;
    LARGE_INTEGER qpc_freq;

    /* History */
    float hist_cpu[FM_HIST_LEN];
    float hist_down[FM_HIST_LEN];
    float hist_up[FM_HIST_LEN];
    int hist_count;
};

static double clampd(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static ULARGE_INTEGER u64_from_ft(const FILETIME *ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    return u;
}

/* ------------------------------------------------------------------------- */
/* Static system information                                                  */
/* ------------------------------------------------------------------------- */
static void strip_tokens(wchar_t *s, const wchar_t *token)
{
    size_t tl = wcslen(token);
    wchar_t *p;
    while ((p = wcsstr(s, token)) != NULL) wmemmove(p, p + tl, wcslen(p + tl) + 1);
}

static void collapse_spaces(wchar_t *s)
{
    wchar_t *r = s;
    while (*r == L' ' || *r == L'\t') r++;
    size_t o = 0;
    BOOL last_space = FALSE;
    for (; *r; r++) {
        if (*r == L' ' || *r == L'\t') {
            if (!last_space && o > 0) s[o++] = L' ';
            last_space = TRUE;
        } else {
            s[o++] = *r;
            last_space = FALSE;
        }
    }
    while (o > 0 && s[o - 1] == L' ') o--;
    s[o] = 0;
}

static void clean_cpu_name(const wchar_t *src, wchar_t *dst, size_t dst_count)
{
    wchar_t tmp[256];
    wcsncpy(tmp, src, 255);
    tmp[255] = 0;
    strip_tokens(tmp, L"(R)");
    strip_tokens(tmp, L"(TM)");
    strip_tokens(tmp, L"CPU");
    strip_tokens(tmp, L"Processor");
    collapse_spaces(tmp);
    wcsncpy(dst, tmp, dst_count - 1);
    dst[dst_count - 1] = 0;
}

static void clean_gpu_name(const wchar_t *src, wchar_t *dst, size_t dst_count)
{
    wchar_t tmp[192];
    wcsncpy(tmp, src, 191);
    tmp[191] = 0;
    strip_tokens(tmp, L"(R)");
    strip_tokens(tmp, L"(TM)");
    collapse_spaces(tmp);

    wchar_t *s = tmp;
    static const wchar_t *prefixes[] = {
        L"NVIDIA GeForce ", L"NVIDIA ", L"AMD Radeon ", L"AMD ",
        L"Intel ", L"ASUS ", L"MSI ", L"Gigabyte ", L"EVGA ", L"ZOTAC ",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t pl = wcslen(prefixes[i]);
        if (!wcsncmp(s, prefixes[i], pl)) { s += pl; break; }
    }
    wchar_t *cut = wcsstr(s, L" with Max-Q");
    if (cut) *cut = 0;
    cut = wcsstr(s, L" Laptop GPU");
    if (cut) *cut = 0;
    cut = wcsstr(s, L" Mobile");
    if (cut) *cut = 0;
    collapse_spaces(s);
    if (!s[0]) s = L"显卡";
    wcsncpy(dst, s, dst_count - 1);
    dst[dst_count - 1] = 0;
}

static void init_cpu_static(FmMonitor *m)
{
    wchar_t raw[256] = L"";
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                      0, KEY_READ, &key) == ERROR_SUCCESS) {
        DWORD type = 0, size = sizeof(raw);
        if (RegQueryValueExW(key, L"ProcessorNameString", NULL, &type, (BYTE *)raw, &size) != ERROR_SUCCESS)
            raw[0] = 0;
        DWORD mhz = 0;
        size = sizeof(mhz);
        if (RegQueryValueExW(key, L"~MHz", NULL, &type, (BYTE *)&mhz, &size) == ERROR_SUCCESS)
            m->base_mhz = (double)mhz;
        RegCloseKey(key);
    }
    clean_cpu_name(raw, m->cpu_name, 128);
    if (!m->cpu_name[0]) wcsncpy(m->cpu_name, L"Unknown CPU", 127);

    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    if (len > 0) {
        BYTE *buf = (BYTE *)malloc(len);
        if (buf) {
            if (GetLogicalProcessorInformationEx(RelationProcessorCore,
                                                 (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
                BYTE *p = buf;
                int cores = 0;
                while (p < buf + len) {
                    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX info = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)p;
                    if (info->Relationship == RelationProcessorCore) cores++;
                    if (info->Size == 0) break;
                    p += info->Size;
                }
                m->phys_cores = cores;
            }
            free(buf);
        }
    }
    m->logical_cpus = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (m->logical_cpus <= 0) m->logical_cpus = 1;
    if (m->phys_cores <= 0) m->phys_cores = m->logical_cpus;
}

static void init_cpu_runtime(FmMonitor *m)
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll)
        m->nt_query = (FmNtQuerySystemInformation_t)(void *)GetProcAddress(ntdll, "NtQuerySystemInformation");
    HMODULE powr = LoadLibraryW(L"powrprof.dll");
    if (powr)
        m->nt_power = (FmCallNtPowerInformation_t)(void *)GetProcAddress(powr, "CallNtPowerInformation");
}

/* ------------------------------------------------------------------------- */
/* GPU identity from the display-adapter class key                            */
/* ------------------------------------------------------------------------- */
static unsigned long long reg_read_u64(HKEY key, const wchar_t *name)
{
    BYTE data[16];
    DWORD type = 0, size = sizeof(data);
    if (RegQueryValueExW(key, name, NULL, &type, data, &size) != ERROR_SUCCESS) return 0;
    if (type == REG_QWORD && size >= 8) {
        unsigned long long v = 0;
        memcpy(&v, data, 8);
        return v;
    }
    if (type == REG_DWORD && size >= 4) {
        DWORD v = 0;
        memcpy(&v, data, 4);
        return (unsigned long long)v;
    }
    if (type == REG_BINARY && size >= 8) {
        unsigned long long v = 0;
        memcpy(&v, data, 8);
        return v;
    }
    return 0;
}

static void read_gpu_static(FmMonitor *m);
static void init_gpu_pdh(FmMonitor *m);

static void read_gpu_static(FmMonitor *m)
{
    HKEY base;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
                      0, KEY_READ | KEY_ENUMERATE_SUB_KEYS, &base) != ERROR_SUCCESS)
        return;

    wchar_t best_name[192] = L"";
    unsigned long long best_mem = 0;
    BOOL found = FALSE;

    for (DWORD idx = 0;; idx++) {
        wchar_t subname[64];
        DWORD nlen = 64;
        if (RegEnumKeyExW(base, idx, subname, &nlen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (wcslen(subname) != 4) continue;
        HKEY sub;
        if (RegOpenKeyExW(base, subname, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;

        wchar_t desc[192] = L"";
        DWORD type = 0, size = sizeof(desc);
        if (RegQueryValueExW(sub, L"DriverDesc", NULL, &type, (BYTE *)desc, &size) != ERROR_SUCCESS)
            desc[0] = 0;
        unsigned long long mem = reg_read_u64(sub, L"HardwareInformation.qwMemorySize");
        if (!mem) mem = reg_read_u64(sub, L"HardwareInformation.MemorySize");
        RegCloseKey(sub);

        if (!desc[0]) continue;
        if (wcsstr(desc, L"Microsoft Basic Display") || wcsstr(desc, L"Microsoft Remote Display")) continue;
        if (wcsstr(desc, L"Virtual Display") || wcsstr(desc, L"Indirect Display")) continue;

        if (!found || mem > best_mem) {
            wcsncpy(best_name, desc, 191);
            best_name[191] = 0;
            best_mem = mem;
            found = TRUE;
        }
    }
    RegCloseKey(base);

    if (found) {
        clean_gpu_name(best_name, m->gpu_name, 128);
        m->gpu_vram_total = best_mem;
        m->gpu_has_static = TRUE;
    }
}

/* ------------------------------------------------------------------------- */
/* PDH helpers                                                                */
/* ------------------------------------------------------------------------- */
static PDH_FMT_COUNTERVALUE_ITEM_W *pdh_read_array(PDH_HCOUNTER counter, DWORD *count_out)
{
    DWORD size = 0, count = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, NULL);
    if ((DWORD)st != PDH_MORE_DATA || size == 0) return NULL;
    PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(size);
    if (!items) return NULL;
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS) {
        free(items);
        return NULL;
    }
    *count_out = count;
    return items;
}

static BOOL pdh_item_ok(const PDH_FMT_COUNTERVALUE_ITEM_W *it)
{
    DWORD cs = it->FmtValue.CStatus;
    return cs == PDH_CSTATUS_VALID_DATA || cs == PDH_CSTATUS_NEW_DATA;
}

static void init_gpu_pdh(FmMonitor *m)
{
    if (PdhOpenQueryW(NULL, 0, &m->gpu_query) != ERROR_SUCCESS) return;
    if (PdhAddEnglishCounterW(m->gpu_query, L"\\GPU Engine(*)\\Utilization Percentage",
                              0, &m->gpu_util_c) != ERROR_SUCCESS) {
        PdhCloseQuery(m->gpu_query);
        m->gpu_query = NULL;
        return;
    }
    if (PdhAddEnglishCounterW(m->gpu_query, L"\\GPU Adapter Memory(*)\\Dedicated Usage",
                              0, &m->gpu_mem_c) != ERROR_SUCCESS)
        m->gpu_mem_c = NULL;
    PdhCollectQueryData(m->gpu_query);
    m->gpu_pdh_ok = TRUE;
    if (!m->gpu_has_static) {
        wcsncpy(m->gpu_name, L"显卡", 127);
        m->gpu_has_static = TRUE;
    }
}

/* ------------------------------------------------------------------------- */
/* Disk throughput via PDH                                                    */
/* ------------------------------------------------------------------------- */
static void init_disk_pdh(FmMonitor *m)
{
    if (PdhOpenQueryW(NULL, 0, &m->disk_query) != ERROR_SUCCESS) return;
    if (PdhAddEnglishCounterW(m->disk_query, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", 0, &m->disk_read_c) != ERROR_SUCCESS ||
        PdhAddEnglishCounterW(m->disk_query, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &m->disk_write_c) != ERROR_SUCCESS ||
        PdhAddEnglishCounterW(m->disk_query, L"\\PhysicalDisk(_Total)\\% Disk Time", 0, &m->disk_active_c) != ERROR_SUCCESS) {
        PdhCloseQuery(m->disk_query);
        m->disk_query = NULL;
        return;
    }
    PdhCollectQueryData(m->disk_query);
    m->disk_pdh_ok = TRUE;
}

static BOOL read_pdh_double(PDH_HCOUNTER c, double *out)
{
    PDH_FMT_COUNTERVALUE v;
    ZeroMemory(&v, sizeof(v));
    if (PdhGetFormattedCounterValue(c, PDH_FMT_DOUBLE, NULL, &v) != ERROR_SUCCESS) return FALSE;
    if (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA) return FALSE;
    *out = v.doubleValue;
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* Volumes                                                                    */
/* ------------------------------------------------------------------------- */
static int cmp_volume(const void *a, const void *b)
{
    const FmVolume *va = (const FmVolume *)a;
    const FmVolume *vb = (const FmVolume *)b;
    BOOL sa = !wcscmp(va->label, L"系统盘");
    BOOL sb = !wcscmp(vb->label, L"系统盘");
    if (sa != sb) return sa ? -1 : 1;
    return (int)va->letter - (int)vb->letter;
}

static void refresh_volumes(FmMonitor *m)
{
    m->vol_refresh_tick = GetTickCount64();
    wchar_t drives[512] = L"";
    DWORD n = GetLogicalDriveStringsW(511, drives);
    if (n == 0 || n >= 511) {
        m->volume_count = 0;
        return;
    }
    wchar_t windir[MAX_PATH] = L"C:\\Windows";
    GetWindowsDirectoryW(windir, MAX_PATH);
    wchar_t sys_letter = (wchar_t)towupper(windir[0]);

    FmVolume list[FM_MAX_VOLUMES];
    int count = 0;
    for (wchar_t *p = drives; *p && count < FM_MAX_VOLUMES; p += wcslen(p) + 1) {
        if (GetDriveTypeW(p) != DRIVE_FIXED) continue;
        ULARGE_INTEGER avail, total, freeb;
        if (!GetDiskFreeSpaceExW(p, &avail, &total, &freeb)) continue;
        if (total.QuadPart == 0) continue;

        FmVolume *v = &list[count];
        ZeroMemory(v, sizeof(*v));
        v->letter = (wchar_t)towupper(p[0]);
        v->total = total.QuadPart;
        v->used = total.QuadPart > freeb.QuadPart ? total.QuadPart - freeb.QuadPart : 0;

        wchar_t label[64] = L"";
        if (!GetVolumeInformationW(p, label, 64, NULL, NULL, NULL, NULL, 0)) label[0] = 0;
        if (label[0]) {
            wcsncpy(v->label, label, 63);
            v->label[63] = 0;
        } else if (v->letter == sys_letter) {
            wcsncpy(v->label, L"系统盘", 63);
        } else {
            wcsncpy(v->label, L"本地磁盘", 63);
        }
        count++;
    }
    if (count > 1) qsort(list, count, sizeof(FmVolume), cmp_volume);
    memcpy(m->volumes, list, sizeof(FmVolume) * count);
    m->volume_count = count;
}

/* ------------------------------------------------------------------------- */
/* Network                                                                    */
/* ------------------------------------------------------------------------- */
static BOOL contains_any(const wchar_t *hay, const wchar_t *const *needles, int n)
{
    for (int i = 0; i < n; i++) {
        if (wcsstr(hay, needles[i])) return TRUE;
    }
    return FALSE;
}

static BOOL net_is_physical_type(const MIB_IF_ROW2 *r)
{
    return r->Type == 6 || r->Type == 71 || r->Type == 243;
}

static BOOL net_row_usable(const MIB_IF_ROW2 *r)
{
    if (r->OperStatus != 1) return FALSE;        /* IfOperStatusUp */
    if (r->MediaConnectState == 2) return FALSE; /* MediaConnectStateDisconnected */
    if (r->Type == 24 || r->Type == 131) return FALSE;
    if (!net_is_physical_type(r)) return FALSE;

    static const wchar_t *bad[] = {
        L"WFP", L"QoS", L"LightWeight", L"Light Weight", L"Filter", L"Scheduler",
        L"vEthernet", L"Hyper-V", L"Virtual", L"Pseudo", L"Loopback", L"Teredo",
        L"ISATAP", L"WAN Miniport", L"Kernel Debug", L"Bluetooth", L"Wi-Fi Direct",
        L"Local Area Connection*", L"Packet Scheduler", L"Native MAC",
    };
    if (contains_any(r->Alias, bad, (int)(sizeof(bad) / sizeof(bad[0])))) return FALSE;
    if (contains_any(r->Description, bad, (int)(sizeof(bad) / sizeof(bad[0])))) return FALSE;
    return TRUE;
}

static PMIB_IF_ROW2 net_pick(MIB_IF_TABLE2 *table)
{
    PMIB_IF_ROW2 best = NULL;
    ULONG64 best_bytes = 0;
    for (ULONG i = 0; i < table->NumEntries; i++) {
        PMIB_IF_ROW2 r = &table->Table[i];
        if (!net_row_usable(r)) continue;
        ULONG64 bytes = r->InOctets + r->OutOctets;
        if (!best || bytes > best_bytes) {
            best = r;
            best_bytes = bytes;
        }
    }
    return best;
}

static void sample_network(FmMonitor *m, FmSnapshot *out)
{
    out->net_ok = FALSE;
    out->net_down = 0.0;
    out->net_up = 0.0;
    out->net_name[0] = 0;

    MIB_IF_TABLE2 *table = NULL;
    if (GetIfTable2(&table) != NO_ERROR || !table) {
        m->have_net = FALSE;
        m->net_luid_valid = FALSE;
        wcsncpy(out->net_name, L"未连接", 95);
        return;
    }

    PMIB_IF_ROW2 row = NULL;
    if (m->net_luid_valid) {
        for (ULONG i = 0; i < table->NumEntries; i++) {
            PMIB_IF_ROW2 r = &table->Table[i];
            if (r->InterfaceLuid.Value == m->net_luid && net_row_usable(r)) { row = r; break; }
        }
    }
    if (!row) {
        row = net_pick(table);
        if (!row) {
            m->net_luid_valid = FALSE;
            m->have_net = FALSE;
            wcsncpy(out->net_name, L"未连接", 95);
            wcsncpy(m->net_name, L"未连接", 95);
            FreeMibTable(table);
            return;
        }
        m->net_luid = row->InterfaceLuid.Value;
        m->net_luid_valid = TRUE;
        m->have_net = FALSE;
        const wchar_t *nm = row->Alias[0] ? row->Alias : row->Description;
        wcsncpy(m->net_name, nm, 95);
        m->net_name[95] = 0;
    }

    wcsncpy(out->net_name, m->net_name, 95);
    out->net_name[95] = 0;

    ULONG64 now = GetTickCount64();
    if (m->have_net && now > m->net_prev_tick) {
        double dt = (double)(now - m->net_prev_tick) / 1000.0;
        ULONG64 din = row->InOctets >= m->net_prev_in ? row->InOctets - m->net_prev_in : row->InOctets;
        ULONG64 dout = row->OutOctets >= m->net_prev_out ? row->OutOctets - m->net_prev_out : row->OutOctets;
        out->net_down = (double)din / dt;
        out->net_up = (double)dout / dt;
        out->net_ok = TRUE;
    }
    m->net_prev_in = row->InOctets;
    m->net_prev_out = row->OutOctets;
    m->net_prev_tick = now;
    m->have_net = TRUE;
    FreeMibTable(table);
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                  */
/* ------------------------------------------------------------------------- */
FmMonitor *fm_monitor_create(void)
{
    FmMonitor *m = (FmMonitor *)calloc(1, sizeof(FmMonitor));
    if (!m) return NULL;
    QueryPerformanceFrequency(&m->qpc_freq);
    init_cpu_static(m);
    init_cpu_runtime(m);
    read_gpu_static(m);
    init_gpu_pdh(m);
    init_disk_pdh(m);
    refresh_volumes(m);
    return m;
}

void fm_monitor_destroy(FmMonitor *m)
{
    if (!m) return;
    if (m->gpu_query) PdhCloseQuery(m->gpu_query);
    if (m->disk_query) PdhCloseQuery(m->disk_query);
    free(m);
}

void fm_monitor_reset_baseline(FmMonitor *m)
{
    if (!m) return;
    m->have_cpu = FALSE;
    m->prev_proc_count = 0;
    m->have_net = FALSE;
    m->net_luid_valid = FALSE;
    m->have_self = FALSE;
}

static void history_push_value(float *arr, int count, float v)
{
    /* The valid window always lives at the tail: [FM_HIST_LEN - count .. FM_HIST_LEN - 1]. */
    (void)count;
    memmove(arr, arr + 1, sizeof(float) * (FM_HIST_LEN - 1));
    arr[FM_HIST_LEN - 1] = v;
}

static void history_push_all(FmMonitor *m, const FmSnapshot *out)
{
    int c = m->hist_count;
    history_push_value(m->hist_cpu, c, (float)out->cpu_total);
    history_push_value(m->hist_down, c, (float)out->net_down);
    history_push_value(m->hist_up, c, (float)out->net_up);
    if (c < FM_HIST_LEN) m->hist_count = c + 1;
}

static void sample_cpu(FmMonitor *m, FmSnapshot *out, BOOL baseline_only)
{
    FILETIME fi, fk, fu;
    GetSystemTimes(&fi, &fk, &fu);
    ULARGE_INTEGER idle = u64_from_ft(&fi), kernel = u64_from_ft(&fk), user = u64_from_ft(&fu);

    double total_pct = 0.0;
    if (!baseline_only) {
        ULONGLONG di = idle.QuadPart - m->prev_idle.QuadPart;
        ULONGLONG dk = kernel.QuadPart - m->prev_kernel.QuadPart;
        ULONGLONG du = user.QuadPart - m->prev_user.QuadPart;
        ULONGLONG dt = dk + du;
        if (dt > 0) {
            total_pct = clampd(100.0 * (double)(dt > di ? dt - di : 0) / (double)dt, 0.0, 100.0);
            m->last_cpu_total = total_pct;
        } else {
            total_pct = m->last_cpu_total;
        }
    }
    m->prev_idle = idle;
    m->prev_kernel = kernel;
    m->prev_user = user;
    m->have_cpu = TRUE;
    out->cpu_total = total_pct;

    /* per logical processor utilisation */
    int nproc = 0;
    FmProcPerf cur[FM_MAX_CORES];
    ZeroMemory(cur, sizeof(cur));
    if (m->nt_query) {
        ULONG ret = 0;
        if (m->nt_query(8 /* SystemProcessorPerformanceInformation */, cur, sizeof(cur), &ret) == 0) {
            nproc = (int)(ret / sizeof(FmProcPerf));
            if (nproc > FM_MAX_CORES) nproc = FM_MAX_CORES;
        }
    }
    for (int i = 0; i < nproc; i++) {
        double u = 0.0;
        if (!baseline_only && i < m->prev_proc_count) {
            ULONGLONG di = (ULONGLONG)(cur[i].IdleTime.QuadPart - m->prev_proc[i].IdleTime.QuadPart);
            ULONGLONG dk = (ULONGLONG)(cur[i].KernelTime.QuadPart - m->prev_proc[i].KernelTime.QuadPart);
            ULONGLONG du = (ULONGLONG)(cur[i].UserTime.QuadPart - m->prev_proc[i].UserTime.QuadPart);
            ULONGLONG dt = dk + du;
            if (dt > 0) u = clampd(100.0 * (double)(dt > di ? dt - di : 0) / (double)dt, 0.0, 100.0);
        }
        out->cpu_cores[i] = u;
    }
    memcpy(m->prev_proc, cur, sizeof(FmProcPerf) * nproc);
    m->prev_proc_count = nproc;

    out->cpu_core_count = m->phys_cores;
    out->cpu_thread_count = m->logical_cpus;
    out->cpu_sampled_cores = nproc;
    wcsncpy(out->cpu_name, m->cpu_name, 127);
    out->cpu_name[127] = 0;

    /* current clock */
    double mhz = 0.0;
    if (m->nt_power) {
        FmProcPower pp[256];
        ZeroMemory(pp, sizeof(pp));
        int want = m->logical_cpus;
        if (want < 1) want = 1;
        if (want > 256) want = 256;
        if (m->nt_power(11 /* ProcessorInformation */, NULL, 0, pp, sizeof(FmProcPower) * want) == 0) {
            double sum = 0.0;
            int cnt = 0;
            for (int i = 0; i < want; i++) {
                if (pp[i].CurrentMhz > 0) { sum += pp[i].CurrentMhz; cnt++; }
            }
            if (cnt > 0) mhz = sum / cnt;
        }
    }
    if (mhz <= 0.0) mhz = m->base_mhz;
    out->cpu_mhz = mhz;
}

static double sample_gpu_util(FmMonitor *m)
{
    double result = 0.0;
    DWORD count = 0;
    PDH_FMT_COUNTERVALUE_ITEM_W *items = pdh_read_array(m->gpu_util_c, &count);
    if (!items) return 0.0;

    /* Sum per engine type and report the busiest engine (Task Manager style). */
    struct { wchar_t key[32]; double sum; } groups[16];
    int ng = 0;
    for (DWORD i = 0; i < count; i++) {
        if (!pdh_item_ok(&items[i])) continue;
        const wchar_t *name = items[i].szName ? items[i].szName : L"";
        const wchar_t *et = wcsstr(name, L"engtype_");
        et = et ? et + 8 : L"all";
        int g = -1;
        for (int k = 0; k < ng; k++) {
            if (!wcscmp(groups[k].key, et)) { g = k; break; }
        }
        if (g < 0) {
            if (ng >= 16) continue;
            g = ng++;
            wcsncpy(groups[g].key, et, 31);
            groups[g].key[31] = 0;
            groups[g].sum = 0.0;
        }
        groups[g].sum += items[i].FmtValue.doubleValue;
    }
    for (int k = 0; k < ng; k++) {
        if (groups[k].sum > result) result = groups[k].sum;
    }
    free(items);
    return clampd(result, 0.0, 100.0);
}

static BOOL sample_gpu_mem(FmMonitor *m, double *bytes_out)
{
    *bytes_out = 0.0;
    if (!m->gpu_mem_c) return FALSE;
    DWORD count = 0;
    PDH_FMT_COUNTERVALUE_ITEM_W *items = pdh_read_array(m->gpu_mem_c, &count);
    if (!items) return FALSE;
    BOOL got = FALSE;
    double best = 0.0;
    for (DWORD i = 0; i < count; i++) {
        if (!pdh_item_ok(&items[i])) continue;
        double v = items[i].FmtValue.doubleValue;
        if (v < 0.0) v = 0.0;
        if (!got || v > best) { best = v; got = TRUE; }
    }
    free(items);
    *bytes_out = best;
    return got;
}

static void sample_gpu(FmMonitor *m, FmSnapshot *out)
{
    FmGpuInfo *g = &out->gpu;
    ZeroMemory(g, sizeof(*g));
    if (!m->gpu_pdh_ok && !m->gpu_has_static) return;

    g->present = TRUE;
    wcsncpy(g->name, m->gpu_name, 127);
    g->name[127] = 0;

    if (m->gpu_pdh_ok && PdhCollectQueryData(m->gpu_query) == ERROR_SUCCESS) {
        g->util = sample_gpu_util(m);
        double used_bytes = 0.0;
        BOOL got_mem = sample_gpu_mem(m, &used_bytes);
        if (got_mem && m->gpu_vram_total > 0) {
            g->has_mem = TRUE;
            g->mem_total = m->gpu_vram_total;
            g->mem_used = (unsigned long long)(used_bytes > 0.5 ? used_bytes : 0.0);
        }
    }
}

static void sample_disk(FmMonitor *m, FmSnapshot *out)
{
    out->disk_ok = FALSE;
    out->disk_read = out->disk_write = out->disk_active = 0.0;
    if (!m->disk_pdh_ok) return;
    if (PdhCollectQueryData(m->disk_query) != ERROR_SUCCESS) return;
    double rd = 0.0, wr = 0.0, ac = 0.0;
    BOOL ok_r = read_pdh_double(m->disk_read_c, &rd);
    BOOL ok_w = read_pdh_double(m->disk_write_c, &wr);
    BOOL ok_a = read_pdh_double(m->disk_active_c, &ac);
    if (ok_r) out->disk_read = rd < 0.0 ? 0.0 : rd;
    if (ok_w) out->disk_write = wr < 0.0 ? 0.0 : wr;
    if (ok_a) out->disk_active = clampd(ac, 0.0, 100.0);
    out->disk_ok = (ok_r || ok_w);
}

void fm_monitor_sample(FmMonitor *m, FmSnapshot *out)
{
    if (!m || !out) return;
    BOOL baseline_only = !m->have_cpu;

    sample_cpu(m, out, baseline_only);
    sample_gpu(m, out);
    sample_network(m, out);

    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        out->mem_total = ms.ullTotalPhys;
        out->mem_avail = ms.ullAvailPhys;
        out->mem_used = out->mem_total > out->mem_avail ? out->mem_total - out->mem_avail : 0;
        out->mem_percent = out->mem_total ? 100.0 * (double)out->mem_used / (double)out->mem_total : 0.0;
    }

    sample_disk(m, out);

    ULONG64 now = GetTickCount64();
    if (now - m->vol_refresh_tick >= 5000) refresh_volumes(m);
    out->volume_count = m->volume_count;
    memcpy(out->volumes, m->volumes, sizeof(FmVolume) * m->volume_count);
    out->uptime_ms = now;

    PROCESS_MEMORY_COUNTERS_EX pmc;
    ZeroMemory(&pmc, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
        out->self_ws_mb = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
        out->self_private_mb = (double)pmc.PrivateUsage / (1024.0 * 1024.0);
    }

    FILETIME ct, et, kt, ut;
    if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
        ULARGE_INTEGER k = u64_from_ft(&kt), u = u64_from_ft(&ut);
        LARGE_INTEGER nowq;
        QueryPerformanceCounter(&nowq);
        double self_cpu = 0.0;
        if (m->have_self && nowq.QuadPart > m->self_prev_qpc.QuadPart && m->qpc_freq.QuadPart > 0) {
            double wall = (double)(nowq.QuadPart - m->self_prev_qpc.QuadPart) / (double)m->qpc_freq.QuadPart;
            double proc = (double)((k.QuadPart + u.QuadPart) - (m->self_prev_kernel.QuadPart + m->self_prev_user.QuadPart)) * 1e-7;
            if (wall > 0.0 && m->logical_cpus > 0)
                self_cpu = clampd(proc / wall * 100.0 / (double)m->logical_cpus, 0.0, 100.0);
        }
        m->self_prev_kernel = k;
        m->self_prev_user = u;
        m->self_prev_qpc = nowq;
        m->have_self = TRUE;
        out->self_cpu_pct = baseline_only ? 0.0 : self_cpu;
    }

    if (!baseline_only) history_push_all(m, out);
    out->hist_count = m->hist_count;
    memcpy(out->hist_cpu, m->hist_cpu, sizeof(m->hist_cpu));
    memcpy(out->hist_down, m->hist_down, sizeof(m->hist_down));
    memcpy(out->hist_up, m->hist_up, sizeof(m->hist_up));
}
