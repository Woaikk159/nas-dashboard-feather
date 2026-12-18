#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000000
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

#include "telemetry.h"

#ifndef PDH_CSTATUS_VALID_DATA
#define PDH_CSTATUS_VALID_DATA 0x00000000L
#endif
#ifndef PDH_CSTATUS_NEW_DATA
#define PDH_CSTATUS_NEW_DATA 0x00000001L
#endif

/* Intel XTU kernel driver (iocbios2.sys) exposes a small MSR read interface.
   Reading the digital thermal sensors needs this admin-only device; no
   third-party monitoring process is required. */
#define XTU_MSR_IOCTL 0x89FFE420u
#define MSR_TEMPERATURE_TARGET 0x1A2u
#define MSR_THERM_STATUS 0x19Cu
#define MSR_PACKAGE_THERM_STATUS 0x1B1u

typedef struct {
    BOOL ok;
    BOOL has_power;
    BOOL has_temp;
    BOOL has_util;
    BOOL has_mem;
    BOOL has_clock;
    char name[96];
    double power;
    double temp;
    double util;
    double mem_used;
    double mem_total;
    double clock_mhz;
} NvData;

#define NV_QUERY_TIMEOUT_MS  1000   /* per attempt; nvidia-smi normally takes 40-100 ms */
#define NV_CACHE_TTL_MS      15000  /* reuse the last good sample for at most this long */
#define NV_FAIL_COOLDOWN_MS  5000   /* do not stall the 1 Hz push loop on every failure */

struct FmTelemetry {
    SOCKET sock;
    struct sockaddr_in addr;
    BOOL net_ok;

    PDH_HQUERY q;
    PDH_HCOUNTER c_pwr;   /* \Energy Meter(*)\Power (milliwatts) */
    PDH_HCOUNTER c_tz;    /* \Thermal Zone Information(*)\Temperature (kelvin) */
    BOOL have_pwr;
    BOOL have_tz;
    BOOL pdh_ok;
    PDH_HCOUNTER c_cpu_freq;       /* \Processor Information(*)\Actual Frequency */
    PDH_HCOUNTER c_cpu_perf;       /* \Processor Information(*)\% Processor Performance */
    PDH_HCOUNTER c_cpu_perf_total; /* \Processor Information(_Total)\% Processor Performance */
    PDH_HCOUNTER c_cpu_base;       /* \Processor Information(_Total)\Processor Frequency */
    BOOL have_cpu_freq;
    BOOL have_cpu_perf;
    BOOL have_cpu_perf_total;
    BOOL have_cpu_base;

    HANDLE xtu_dev;               /* \\.\iocbios2 (INVALID_HANDLE_VALUE if unavailable) */
    double xtu_tjmax;             /* TjMax from MSR 0x1A2 */

    unsigned long long seq;

    NvData nv_last;
    ULONGLONG nv_last_tick;
    ULONGLONG nv_next_try;
    BOOL nv_have_last;
};

/* ------------------------------------------------------------------------- */
/* helpers                                                                    */
/* ------------------------------------------------------------------------- */
static double parse_num(const char *s)
{
    if (!s) return -1.0;
    while (*s == ' ' || *s == '\t') s++;
    if (!(*s == '-' || *s == '+' || (*s >= '0' && *s <= '9'))) return -1.0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s) return -1.0;
    return v;
}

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

static BOOL pdh_status_ok(const PDH_FMT_COUNTERVALUE_ITEM_W *it)
{
    DWORD cs = it->FmtValue.CStatus;
    return cs == PDH_CSTATUS_VALID_DATA || cs == PDH_CSTATUS_NEW_DATA;
}

static BOOL pdh_name_is_total(const wchar_t *name)
{
    if (!name) return TRUE;
    size_t n = wcslen(name);
    return _wcsicmp(name, L"_Total") == 0 ||
           (n >= 7 && _wcsicmp(name + n - 7, L",_Total") == 0);
}

static BOOL pdh_read_double(PDH_HCOUNTER counter, double *out)
{
    PDH_FMT_COUNTERVALUE v;
    ZeroMemory(&v, sizeof(v));
    if (PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, NULL, &v) != ERROR_SUCCESS) return FALSE;
    if (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA) return FALSE;
    *out = v.doubleValue;
    return TRUE;
}

/* Actual CPU clock: per-logical-processor PDH counter, with per-core
   Processor Performance fallback.  Call after PdhCollectQueryData(t->q). */
static double read_cpu_mhz_pdh(FmTelemetry *t)
{
    DWORD n = 0;
    double sum = 0.0;
    int cnt = 0;

    if (t->have_cpu_freq) {
        PDH_FMT_COUNTERVALUE_ITEM_W *a = pdh_read_array(t->c_cpu_freq, &n);
        if (a) {
            for (DWORD i = 0; i < n; i++) {
                if (!pdh_status_ok(&a[i]) || pdh_name_is_total(a[i].szName)) continue;
                double v = a[i].FmtValue.doubleValue;
                if (v > 0.0 && v < 100000.0) { sum += v; cnt++; }
            }
            free(a);
            if (cnt > 0) return sum / (double)cnt;
        }
    }

    double base = 0.0;
    if (t->have_cpu_base && pdh_read_double(t->c_cpu_base, &base) && base > 0.0) {
        if (t->have_cpu_perf) {
            sum = 0.0;
            cnt = 0;
            n = 0;
            PDH_FMT_COUNTERVALUE_ITEM_W *a = pdh_read_array(t->c_cpu_perf, &n);
            if (a) {
                for (DWORD i = 0; i < n; i++) {
                    if (!pdh_status_ok(&a[i]) || pdh_name_is_total(a[i].szName)) continue;
                    double pct = a[i].FmtValue.doubleValue;
                    if (pct > 0.0 && pct < 10000.0) { sum += pct; cnt++; }
                }
                free(a);
                if (cnt > 0) return base * (sum / (double)cnt) / 100.0;
            }
        }
        if (t->have_cpu_perf_total) {
            double pct = 0.0;
            if (pdh_read_double(t->c_cpu_perf_total, &pct) && pct > 0.0)
                return base * pct / 100.0;
        }
    }
    return 0.0;
}

/* ------------------------------------------------------------------------- */
/* CPU package / core power (Windows Energy Meter RAPL) + ACPI zone temp      */
/* ------------------------------------------------------------------------- */
static void read_pdh_extras(FmTelemetry *t, double *pwr_pkg, double *pwr_core, double *board_c,
                            double *cpu_mhz)
{
    *pwr_pkg = *pwr_core = *board_c = -1.0;
    *cpu_mhz = 0.0;
    if (!t->pdh_ok) return;
    if (PdhCollectQueryData(t->q) != ERROR_SUCCESS) return;
    *cpu_mhz = read_cpu_mhz_pdh(t);

    if (t->have_pwr) {
        DWORD n = 0;
        PDH_FMT_COUNTERVALUE_ITEM_W *items = pdh_read_array(t->c_pwr, &n);
        if (items) {
            for (DWORD i = 0; i < n; i++) {
                if (!pdh_status_ok(&items[i])) continue;
                double v = items[i].FmtValue.doubleValue;
                if (v < 0.0) continue;
                const wchar_t *nm = items[i].szName;
                if (!nm) continue;
                if (_wcsicmp(nm, L"RAPL_Package0_PKG") == 0) *pwr_pkg = v / 1000.0;
                else if (_wcsicmp(nm, L"RAPL_Package0_PP0") == 0) *pwr_core = v / 1000.0;
            }
            free(items);
        }
    }
    if (t->have_tz) {
        DWORD n = 0;
        PDH_FMT_COUNTERVALUE_ITEM_W *items = pdh_read_array(t->c_tz, &n);
        if (items) {
            for (DWORD i = 0; i < n; i++) {
                if (!pdh_status_ok(&items[i])) continue;
                double k = items[i].FmtValue.doubleValue;
                if (k > 200.0 && k < 500.0) {
                    *board_c = k - 273.15;
                    break;
                }
            }
            free(items);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* CPU temperature from Intel's digital thermal sensor via the XTU driver     */
/* ------------------------------------------------------------------------- */
static BOOL enable_privilege(const wchar_t *name)
{
    HANDLE tok = NULL;
    BOOL ok = FALSE;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return FALSE;
    LUID luid;
    if (LookupPrivilegeValueW(NULL, name, &luid)) {
        TOKEN_PRIVILEGES tp;
        ZeroMemory(&tp, sizeof(tp));
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        SetLastError(0);
        if (AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), NULL, NULL) &&
            GetLastError() == ERROR_SUCCESS)
            ok = TRUE;
    }
    CloseHandle(tok);
    return ok;
}

static BOOL xtu_read_msr(HANDLE dev, DWORD msr, ULONGLONG *val)
{
    if (!dev || dev == INVALID_HANDLE_VALUE) return FALSE;
    struct {
        DWORD msr;
        DWORD pad[2];
    } in;
    in.msr = msr;
    in.pad[0] = in.pad[1] = 0;
    ULONGLONG out = 0;
    DWORD ret = 0;
    if (!DeviceIoControl(dev, XTU_MSR_IOCTL, &in, sizeof(in), &out, sizeof(out), &ret, NULL))
        return FALSE;
    if (ret < sizeof(out)) return FALSE;
    *val = out;
    return TRUE;
}

static double read_cpu_temp_c(FmTelemetry *t)
{
    if (t->xtu_dev == INVALID_HANDLE_VALUE) return -1.0;
    double tj = t->xtu_tjmax > 0.0 ? t->xtu_tjmax : 100.0;
    ULONGLONG v = 0;
    if (xtu_read_msr(t->xtu_dev, MSR_PACKAGE_THERM_STATUS, &v) && ((v >> 31) & 1)) {
        double temp = tj - (double)((v >> 16) & 0x7f);
        if (temp > 0.0 && temp < 150.0) return temp;
    }
    if (xtu_read_msr(t->xtu_dev, MSR_THERM_STATUS, &v) && ((v >> 31) & 1)) {
        double temp = tj - (double)((v >> 16) & 0x7f);
        if (temp > 0.0 && temp < 150.0) return temp;
    }
    return -1.0;
}

/* ------------------------------------------------------------------------- */
/* CPU fan RPM from Nuvoton NCT6796D Super-I/O (via CPUID HWMonitor driver)   */
/* ------------------------------------------------------------------------- */
typedef struct { DWORD port; DWORD val; } Cpio;
static HANDLE g_cpuz = INVALID_HANDLE_VALUE;
static WORD g_fan_base = 0;
static BOOL g_fan_ok = FALSE;
static int nct_read_byte(WORD base, WORD reg);

static BOOL cz_outb(WORD port, BYTE val)
{
    Cpio in = { port, val };
    DWORD out[2] = {0, 0}, got = 0;
    return DeviceIoControl(g_cpuz, 0x9c4024c0u, &in, 8, out, 8, &got, NULL) && got >= 8;
}
static int cz_inb(WORD port)
{
    Cpio in = { port, 0 };
    DWORD out[2] = {0, 0}, got = 0;
    if (!DeviceIoControl(g_cpuz, 0x9c402480u, &in, 8, out, 8, &got, NULL)) return -1;
    return (int)(out[0] & 0xFF);
}
static int cz_sio_read(WORD base, BYTE reg) { cz_outb(base, reg); return cz_inb((WORD)(base + 1)); }

static HANDLE open_cpuz_device(void)
{
    return CreateFileW(L"\\\\.\\CPUZ166", GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
}
static void cpuz_service(BOOL restart)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE svc = OpenServiceW(scm, L"cpuz166", SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (svc) {
        SERVICE_STATUS st;
        if (restart) { ControlService(svc, SERVICE_CONTROL_STOP, &st); Sleep(400); }
        StartServiceW(svc, 0, NULL);
        Sleep(400);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}
/* Needs the CPUID HWMonitor driver (cpuz166), started on demand; the HWMonitor
   GUI itself is not used. NCT6796D: chip ID 0xD42A (mask 0xFFF0 -> 0xD420),
   HWM at SIO LDN 0x0B, I/O base+5, fan register 0x4C2 (= CPUFANIN). */
static void init_cpu_fan(void)
{
    g_fan_ok = FALSE;
    enable_privilege(L"SeSystemEnvironmentPrivilege");
    enable_privilege(L"SeLoadDriverPrivilege");
    g_cpuz = open_cpuz_device();
    if (g_cpuz == INVALID_HANDLE_VALUE) { cpuz_service(FALSE); g_cpuz = open_cpuz_device(); }
    if (g_cpuz == INVALID_HANDLE_VALUE) { cpuz_service(TRUE); g_cpuz = open_cpuz_device(); }
    if (g_cpuz == INVALID_HANDLE_VALUE) return;

    WORD sio = 0x2E;
    cz_outb(sio, 0x87); cz_outb(sio, 0x87);   /* enter SuperIO config */
    int id = (cz_sio_read(sio, 0x20) << 8) | cz_sio_read(sio, 0x21);
    if ((id & 0xFFF0) != 0xD420) { cz_outb(sio, 0xAA); CloseHandle(g_cpuz); g_cpuz = INVALID_HANDLE_VALUE; return; }
    cz_outb(sio, 0x07); cz_outb(sio + 1, 0x0B);   /* HWM logical device */
    int lock = cz_sio_read(sio, 0x28);
    if (lock & 0x10) { cz_outb(sio, 0x28); cz_outb(sio + 1, (BYTE)(lock & ~0x10)); }
    int bh = cz_sio_read(sio, 0x60), bl = cz_sio_read(sio, 0x61);
    WORD hbase = (WORD)((((bh << 8) | bl) & ~7) + 5);   /* NCT6775 IOREGION_OFFSET */
    cz_outb(sio, 0xAA);
    if (hbase < 0x100 || hbase > 0xFFF0) { CloseHandle(g_cpuz); g_cpuz = INVALID_HANDLE_VALUE; return; }
    g_fan_base = hbase;
    g_fan_ok = TRUE;
}
static int nct_read_byte(WORD base, WORD reg)
{
    cz_outb(base, 0x4E);                     /* NCT6775_REG_BANK */
    cz_outb(base + 1, (BYTE)(reg >> 8));
    cz_outb(base, (BYTE)(reg & 0xFF));
    return cz_inb(base + 1);
}
static double read_board_temp_c(void)
{
    if (!g_fan_ok || g_cpuz == INVALID_HANDLE_VALUE) return -1.0;
    int v = nct_read_byte(g_fan_base, 0x27);   /* NCT6796D SYSTIN (source 1) */
    if (v < 0 || v >= 128) return -1.0;
    return (double)v;
}
static int read_cpu_fan_rpm(void)
{
    if (!g_fan_ok || g_cpuz == INVALID_HANDLE_VALUE) return -1;
    int hi = nct_read_byte(g_fan_base, 0x4C2);   /* fan2 = CPUFANIN */
    int lo = nct_read_byte(g_fan_base, 0x4C3);
    if (hi < 0 || lo < 0) return -1;
    int rpm = (hi << 8) | lo;
    if (rpm == 0xFFFF) return -1;
    return rpm;
}
/* ------------------------------------------------------------------------- */
/* NVIDIA GPU telemetry via a hidden nvidia-smi query                         */
/* ------------------------------------------------------------------------- */
/* Non-blocking drain of whatever is currently buffered in the pipe. */
static size_t drain_pipe(HANDLE rd, char *buf, size_t cap, size_t total)
{
    for (;;) {
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) || avail == 0) break;
        size_t space = cap - 1 - total;
        if (space == 0) {
            char sink[128];
            DWORD want = avail < sizeof(sink) ? avail : (DWORD)sizeof(sink);
            if (!ReadFile(rd, sink, want, &got, NULL) || got == 0) break;
        } else {
            DWORD want = avail < (DWORD)space ? avail : (DWORD)space;
            if (!ReadFile(rd, buf + total, want, &got, NULL) || got == 0) break;
            total += got;
        }
    }
    return total;
}

static BOOL query_nvidia_once(NvData *out)
{
    ZeroMemory(out, sizeof(*out));
    out->power = out->temp = out->util = out->mem_used = out->mem_total = out->clock_mhz = -1.0;

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return FALSE;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    wchar_t cmd[] =
        L"nvidia-smi.exe --query-gpu=name,power.draw,temperature.gpu,utilization.gpu,memory.used,memory.total,clocks.current.graphics"
        L" --format=csv,noheader,nounits";
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return FALSE;
    }
    char buf[512];
    DWORD total = 0;
    ULONGLONG deadline = GetTickCount64() + NV_QUERY_TIMEOUT_MS;
    BOOL timed_out = FALSE, exited = FALSE;
    for (;;) {
        total = drain_pipe(rd, buf, sizeof(buf), total);
        DWORD w = WaitForSingleObject(pi.hProcess, 10);
        if (w == WAIT_OBJECT_0) { exited = TRUE; break; }
        if (w == WAIT_FAILED || GetTickCount64() >= deadline) { timed_out = TRUE; break; }
    }
    if (timed_out) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000); /* reap before closing handles */
    } else if (exited) {
        total = drain_pipe(rd, buf, sizeof(buf), total);
    }
    buf[total] = 0;
    CloseHandle(rd);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (timed_out) return FALSE;

    char *nl = strchr(buf, '\n');
    if (nl) *nl = 0;
    nl = strchr(buf, '\r');
    if (nl) *nl = 0;
    if (!buf[0]) return FALSE;

    char *fields[7];
    int nf = 0;
    char *p = buf;
    while (nf < 7) {
        fields[nf++] = p;
        char *c = strchr(p, ',');
        if (!c) break;
        *c = 0;
        p = c + 1;
    }
    if (nf < 7) return FALSE;
    for (int i = 0; i < 7; i++) {
        char *s = fields[i];
        while (*s == ' ' || *s == '\t') s++;
        size_t len = strlen(s);
        while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) s[--len] = 0;
        fields[i] = s;
    }
    strncpy(out->name, fields[0], sizeof(out->name) - 1);
    out->power = parse_num(fields[1]);
    out->temp = parse_num(fields[2]);
    out->util = parse_num(fields[3]);
    out->mem_used = parse_num(fields[4]);
    out->mem_total = parse_num(fields[5]);
    out->clock_mhz = parse_num(fields[6]);
    out->has_power = out->power >= 0.0;
    out->has_temp = out->temp >= 0.0;
    out->has_util = out->util >= 0.0;
    out->has_mem = out->mem_used >= 0.0 && out->mem_total > 0.0;
    out->has_clock = out->clock_mhz >= 0.0;
    out->ok = TRUE;
    return TRUE;
}

static BOOL query_nvidia(NvData *out)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (query_nvidia_once(out)) return TRUE;
        if (attempt == 0) Sleep(50);
    }
    return FALSE;
}

/* ------------------------------------------------------------------------- */
/* JSON buffer helpers                                                        */
/* ------------------------------------------------------------------------- */
static int j_add(char *out, int pos, int cap, const char *fmt, ...)
{
    if (pos >= cap - 1) return cap - 1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + pos, (size_t)(cap - pos), fmt, ap);
    va_end(ap);
    if (n < 0) return pos;
    if (pos + n >= cap) return cap - 1;
    return pos + n;
}

static int j_str(char *out, int pos, int cap, const char *s)
{
    if (pos < cap - 1) out[pos++] = '"';
    if (s) {
        for (; *s && pos < cap - 2; s++) {
            unsigned char c = (unsigned char)*s;
            if (c == '"' || c == '\\') {
                if (pos < cap - 3) {
                    out[pos++] = '\\';
                    out[pos++] = (char)c;
                }
            } else if (c == '\n') {
                if (pos < cap - 3) {
                    out[pos++] = '\\';
                    out[pos++] = 'n';
                }
            } else if (c == '\r' || c == '\t') {
                if (pos < cap - 2) out[pos++] = ' ';
            } else if (c < 0x20) {
                /* skip other control characters */
            } else {
                out[pos++] = (char)c;
            }
        }
    }
    if (pos < cap - 1) out[pos++] = '"';
    return pos;
}

static int j_wstr(char *out, int pos, int cap, const wchar_t *ws)
{
    char tmp[384];
    tmp[0] = 0;
    if (ws && ws[0]) {
        WideCharToMultiByte(CP_UTF8, 0, ws, -1, tmp, sizeof(tmp), NULL, NULL);
        tmp[sizeof(tmp) - 1] = 0;
    }
    return j_str(out, pos, cap, tmp);
}

/* ------------------------------------------------------------------------- */
/* public API                                                                 */
/* ------------------------------------------------------------------------- */
FmTelemetry *fm_telemetry_create(const wchar_t *target)
{
    if (!target || !target[0]) return NULL;
    FmTelemetry *t = (FmTelemetry *)calloc(1, sizeof(FmTelemetry));
    if (!t) return NULL;
    t->sock = INVALID_SOCKET;

    wchar_t hostw[256];
    wcsncpy(hostw, target, 255);
    hostw[255] = 0;
    wchar_t *portw = wcsrchr(hostw, L':');
    const wchar_t *port = L"8091";
    if (portw) {
        *portw = 0;
        if (portw[1]) port = portw + 1;
    }
    if (!hostw[0]) {
        free(t);
        return NULL;
    }

    char host[256];
    WideCharToMultiByte(CP_UTF8, 0, hostw, -1, host, sizeof(host), NULL, NULL);
    char port_a[16];
    WideCharToMultiByte(CP_UTF8, 0, port, -1, port_a, sizeof(port_a), NULL, NULL);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        free(t);
        return NULL;
    }

    struct addrinfo hints;
    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_a, &hints, &res) != 0 || !res) {
        WSACleanup();
        free(t);
        return NULL;
    }
    memcpy(&t->addr, res->ai_addr, sizeof(struct sockaddr_in));
    freeaddrinfo(res);

    t->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (t->sock == INVALID_SOCKET) {
        WSACleanup();
        free(t);
        return NULL;
    }
    t->net_ok = TRUE;
    t->xtu_dev = INVALID_HANDLE_VALUE;
    t->xtu_tjmax = 0.0;

    if (PdhOpenQueryW(NULL, 0, &t->q) == ERROR_SUCCESS) {
        if (PdhAddEnglishCounterW(t->q, L"\\Energy Meter(*)\\Power", 0, &t->c_pwr) == ERROR_SUCCESS)
            t->have_pwr = TRUE;
        if (PdhAddEnglishCounterW(t->q, L"\\Thermal Zone Information(*)\\Temperature", 0, &t->c_tz) == ERROR_SUCCESS)
            t->have_tz = TRUE;
        if (PdhAddEnglishCounterW(t->q, L"\\Processor Information(*)\\Actual Frequency", 0, &t->c_cpu_freq) == ERROR_SUCCESS)
            t->have_cpu_freq = TRUE;
        if (PdhAddEnglishCounterW(t->q, L"\\Processor Information(*)\\% Processor Performance", 0, &t->c_cpu_perf) == ERROR_SUCCESS)
            t->have_cpu_perf = TRUE;
        else if (PdhAddEnglishCounterW(t->q, L"\\Processor Information(_Total)\\% Processor Performance", 0, &t->c_cpu_perf_total) == ERROR_SUCCESS)
            t->have_cpu_perf_total = TRUE;
        if (PdhAddEnglishCounterW(t->q, L"\\Processor Information(_Total)\\Processor Frequency", 0, &t->c_cpu_base) == ERROR_SUCCESS)
            t->have_cpu_base = TRUE;
        if (t->have_pwr || t->have_tz || t->have_cpu_freq || t->have_cpu_perf ||
            t->have_cpu_perf_total || t->have_cpu_base) {
            PdhCollectQueryData(t->q);
            t->pdh_ok = TRUE;
        }
    }

    if (enable_privilege(L"SeSystemEnvironmentPrivilege")) {
        HANDLE h = CreateFileW(L"\\\\.\\iocbios2", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            t->xtu_dev = h;
            ULONGLONG v = 0;
            if (xtu_read_msr(h, MSR_TEMPERATURE_TARGET, &v)) {
                double tj = (double)((v >> 16) & 0xFF);
                if (tj >= 50.0 && tj <= 130.0) t->xtu_tjmax = tj;
            }
        }
    }
    init_cpu_fan();
    return t;
}

void fm_telemetry_destroy(FmTelemetry *t)
{
    if (!t) return;
    if (t->sock != INVALID_SOCKET) closesocket(t->sock);
    if (t->q) PdhCloseQuery(t->q);
    if (t->xtu_dev != INVALID_HANDLE_VALUE) CloseHandle(t->xtu_dev);
    if (g_cpuz != INVALID_HANDLE_VALUE) { CloseHandle(g_cpuz); g_cpuz = INVALID_HANDLE_VALUE; }
    g_fan_ok = FALSE;
    if (t->net_ok) WSACleanup();
    free(t);
}

BOOL fm_telemetry_send(FmTelemetry *t, const FmSnapshot *s)
{
    if (!t || !s || t->sock == INVALID_SOCKET) return FALSE;

    double pwr_pkg = -1.0, pwr_core = -1.0, board_c = -1.0, cpu_mhz = 0.0;
    read_pdh_extras(t, &pwr_pkg, &pwr_core, &board_c, &cpu_mhz);
    if (cpu_mhz <= 0.0) cpu_mhz = s->cpu_mhz;
    double cpu_temp = read_cpu_temp_c(t);
    int cpu_fan_rpm = read_cpu_fan_rpm();
    double board_super = read_board_temp_c();
    if (board_super >= 0.0) board_c = board_super;

    NvData nv;
    ZeroMemory(&nv, sizeof(nv));
    nv.power = nv.temp = nv.util = nv.mem_used = nv.mem_total = nv.clock_mhz = -1.0;
    ULONGLONG now = GetTickCount64();
    if (now >= t->nv_next_try) {
        NvData fresh;
        if (query_nvidia(&fresh)) {
            t->nv_last = fresh;
            t->nv_last_tick = now;
            t->nv_have_last = TRUE;
            t->nv_next_try = 0;
            nv = fresh;
        } else {
            t->nv_next_try = now + NV_FAIL_COOLDOWN_MS;
        }
    }
    if (!nv.ok && t->nv_have_last && now - t->nv_last_tick <= NV_CACHE_TTL_MS) {
        nv = t->nv_last; /* short grace period: keep last good NVIDIA sample */
    }

    wchar_t hostw[128];
    DWORD hn = 128;
    hostw[0] = 0;
    GetComputerNameW(hostw, &hn);

    char *b = (char *)malloc(8192);
    if (!b) return FALSE;
    int cap = 8192;
    int p = 0;
    t->seq++;

    p = j_add(b, p, cap, "{\"t\":\"pc\",\"seq\":%llu,\"host\":", t->seq);
    p = j_wstr(b, p, cap, hostw);
    p = j_add(b, p, cap, ",\"cpu_name\":");
    p = j_wstr(b, p, cap, s->cpu_name);
    p = j_add(b, p, cap,
              ",\"cpu_total\":%.1f,\"cpu_cores\":%d,\"cpu_threads\":%d,\"cpu_mhz\":%.0f,\"threads\":[",
              s->cpu_total, s->cpu_core_count, s->cpu_thread_count, cpu_mhz);
    int nt = s->cpu_sampled_cores;
    if (nt > s->cpu_thread_count) nt = s->cpu_thread_count;
    if (nt > FM_MAX_CORES) nt = FM_MAX_CORES;
    if (nt < 0) nt = 0;
    for (int i = 0; i < nt; i++) {
        double v = s->cpu_cores[i];
        if (v < 0.0) v = 0.0;
        if (v > 100.0) v = 100.0;
        p = j_add(b, p, cap, "%s%.0f", i ? "," : "", v);
    }

    const wchar_t *gname = s->gpu.present ? s->gpu.name : L"";
    wchar_t nvw[96];
    nvw[0] = 0;
    if (nv.ok && nv.name[0]) {
        MultiByteToWideChar(CP_UTF8, 0, nv.name, -1, nvw, 96);
        nvw[95] = 0;
        gname = nvw;
    }
    double gutil = nv.has_util ? nv.util : (s->gpu.present ? s->gpu.util : -1.0);
    double gmem_used = nv.has_mem ? nv.mem_used * 1048576.0 : (s->gpu.has_mem ? (double)s->gpu.mem_used : -1.0);
    double gmem_total = nv.has_mem ? nv.mem_total * 1048576.0 : (s->gpu.has_mem ? (double)s->gpu.mem_total : -1.0);
    p = j_add(b, p, cap, "],\"gpu_name\":");
    p = j_wstr(b, p, cap, gname);
    p = j_add(b, p, cap,
              ",\"gpu_util\":%.1f,\"gpu_mem_used\":%.0f,\"gpu_mem_total\":%.0f,"
              "\"gpu_temp\":%.1f,\"gpu_power\":%.2f,\"gpu_clock\":%.0f",
              gutil, gmem_used, gmem_total, nv.has_temp ? nv.temp : -1.0,
              nv.has_power ? nv.power : -1.0, nv.has_clock ? nv.clock_mhz : -1.0);

    p = j_add(b, p, cap,
              ",\"mem_pct\":%.1f,\"mem_total\":%.0f,\"mem_used\":%.0f,\"mem_avail\":%.0f",
              s->mem_percent, (double)s->mem_total, (double)s->mem_used, (double)s->mem_avail);

    p = j_add(b, p, cap, ",\"net_name\":");
    p = j_wstr(b, p, cap, s->net_name);
    p = j_add(b, p, cap, ",\"net_down\":%.0f,\"net_up\":%.0f", s->net_down, s->net_up);

    p = j_add(b, p, cap,
              ",\"disk_read\":%.0f,\"disk_write\":%.0f,\"disk_active\":%.1f",
              s->disk_read, s->disk_write, s->disk_active);

    p = j_add(b, p, cap, ",\"vols\":[");
    for (int i = 0; i < s->volume_count && i < FM_MAX_VOLUMES; i++) {
        p = j_add(b, p, cap, "%s{\"l\":\"%c\",\"label\":", i ? "," : "", (char)s->volumes[i].letter);
        p = j_wstr(b, p, cap, s->volumes[i].label);
        p = j_add(b, p, cap, ",\"used\":%.0f,\"total\":%.0f}", (double)s->volumes[i].used,
                  (double)s->volumes[i].total);
    }
    p = j_add(b, p, cap,
              "],\"pwr_cpu\":%.2f,\"pwr_cpu_core\":%.2f,\"temp_board\":%.1f,\"cpu_temp\":%.1f,\"cpu_fan_rpm\":%d,\"uptime\":%llu}",
              pwr_pkg, pwr_core, board_c, cpu_temp, cpu_fan_rpm, s->uptime_ms / 1000ULL);
    b[p] = 0;

    int sent = sendto(t->sock, b, p, 0, (const struct sockaddr *)&t->addr, sizeof(t->addr));
    free(b);
    return sent == p;
}
