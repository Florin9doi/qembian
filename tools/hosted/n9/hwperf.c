/* hwperf (N9 measurement, 2026-12-03): the SGX microkernel's HWPerf events, one line each, read from user space
   through TI's libsrv_um (SGXReadHWPerfCB), so no kernel module change is needed. The kernel's own reader (patch
   0004, qdiag=10) must be off (qdiag=0): both drain the same ring.
   Each event: "HWP clock_us type(start|end) op frame pid rtdata ordinal info", op names TA, 3D, SPM, TRANSFER, 2D,
   POWER, MK_* (the microkernel's own). RTDATA tells the render target data set of a TA/3D run: how many 3D runs one
   scene (one render target visit) costs.
   Usage (in the GPU chroot with the GL server's environment): hwperf SECONDS > out.txt
   Build: tools/hosted/n9/build-hwperf.sh */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* the 1.17 user API (include4/services.h, sgxapi_km.h): only the parts used, written out so the tool needs no DDK
   headers; layouts for SGX530 (one 3D core, no SGX_FEATURE_EXTENDED_PERF_COUNTERS: 9 counters, 8 misc counters)
   [verified in include4/sgxapi_km.h; that TI's user space has the same layout is checked at run time: the entry after
   the last one written must stay untouched] */
typedef int PVRSRV_ERROR;
typedef struct { uint32_t eDeviceType, eDeviceClass, ui32DeviceIndex; } DevId;     /* no PDUMP build */
typedef struct { void *psConnection; void *hDevCookie; } DevData;
typedef struct {
    uint32_t ui32FrameNo, ui32PID, ui32RTData, ui32Type, ui32Ordinal, ui32Info, ui32Clocksx16;
    uint32_t ui32Counters[1][9];
    uint32_t ui32MiscCounters[1][8];
} Entry;
extern PVRSRV_ERROR PVRSRVConnect(void **ppsConnection, uint32_t ui32SrvFlags);
extern PVRSRV_ERROR PVRSRVDisconnect(void *hConnection);
extern PVRSRV_ERROR PVRSRVEnumerateDevices(const void *psConnection, uint32_t *puiNumDevices, DevId *puiDevIDs);
extern PVRSRV_ERROR PVRSRVAcquireDeviceData(const void *psConnection, uint32_t uiDevIndex, DevData *psDevData,
                                            uint32_t eDeviceType);
extern PVRSRV_ERROR SGXReadHWPerfCB(const DevData *psDevData, uint32_t ui32ArraySize, Entry *psHWPerfCBData,
                                    uint32_t *pui32DataCount, uint32_t *pui32ClockSpeed, uint32_t *pui32HostTimeStamp);
#define DEVICE_TYPE_SGX 7        /* PVRSRV_DEVICE_TYPE_SGX (include4/services.h) */

static const char *opname(uint32_t op)
{
    static char b[16];
    switch (op) {
    case 0x2: return "TRANSFER";
    case 0x3: return "TA";
    case 0x4: return "3D";
    case 0x5: return "2D";
    case 0x6: return "POWER";
    case 0x7: return "PERIODIC";
    case 0x8: return "SPM";
    case 0x101: return "MK_EVENT";
    case 0x102: return "MK_TA";
    case 0x103: return "MK_3D";
    case 0x104: return "MK_2D";
    case 0x105: return "MK_TRANSFER_DUMMY";
    case 0x106: return "MK_TA_DUMMY";
    case 0x107: return "MK_3D_DUMMY";
    case 0x10C: return "MK_HK";
    }
    snprintf(b, sizeof(b), "op%x", op);
    return b;
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 5;
    void *conn = NULL;
    if (PVRSRVConnect(&conn, 0)) {
        fprintf(stderr, "hwperf: PVRSRVConnect failed\n");
        return 1;
    }
    DevId ids[8];
    uint32_t n = 0, idx = ~0u;
    memset(ids, 0, sizeof(ids));
    if (PVRSRVEnumerateDevices(conn, &n, ids)) {
        fprintf(stderr, "hwperf: PVRSRVEnumerateDevices failed\n");
        return 1;
    }
    for (uint32_t i = 0; i < n && i < 8; i++) {
        fprintf(stderr, "hwperf: device %u type %u class %u index %u\n", i, ids[i].eDeviceType, ids[i].eDeviceClass,
                ids[i].ui32DeviceIndex);
        if (ids[i].eDeviceType == DEVICE_TYPE_SGX) {
            idx = ids[i].ui32DeviceIndex;
        }
    }
    DevData dev;
    memset(&dev, 0, sizeof(dev));
    if (idx == ~0u || PVRSRVAcquireDeviceData(conn, idx, &dev, DEVICE_TYPE_SGX)) {
        fprintf(stderr, "hwperf: no SGX device (index %u)\n", idx);
        return 1;
    }
    static Entry e[256];
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t total = 0;
    uint32_t mhz = 0;
    for (;;) {
        uint32_t cnt = 0, clk = 0, host = 0;
        memset(e, 0xa5, sizeof(e));
        PVRSRV_ERROR r = SGXReadHWPerfCB(&dev, 256, e, &cnt, &clk, &host);
        if (r) {
            fprintf(stderr, "hwperf: SGXReadHWPerfCB error %d\n", r);
            return 1;
        }
        if (clk && !mhz) {
            mhz = clk;
            fprintf(stderr, "hwperf: SGX clock %u Hz\n", clk);
        }
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t ty = e[i].ui32Type, op = ty & ((1u << 28) - 1);
            printf("HWP %u %s %s %u %u %08x %u %u\n", e[i].ui32Clocksx16, ty >> 28 ? "end" : "start", opname(op),
                   e[i].ui32FrameNo, e[i].ui32PID, e[i].ui32RTData, e[i].ui32Ordinal, e[i].ui32Info);
        }
        if (cnt) {          /* time base check: the host clock at this read next to the newest entry's clock field */
            struct timespec h;
            clock_gettime(CLOCK_MONOTONIC, &h);
            printf("HWT %llu %u %u\n", (unsigned long long)h.tv_sec * 1000000ull + h.tv_nsec / 1000,
                   e[cnt - 1].ui32Clocksx16, clk);
        }
        total += cnt;
        static int dumped;
        if (cnt >= 3 && !dumped && getenv("HWPERF_RAW")) {      /* layout check: the raw words of the first entries */
            dumped = 1;
            const uint32_t *w = (const uint32_t *)e;
            for (int k = 0; k < 3 * (int)(sizeof(Entry) / 4) + 8; k++) {
                fprintf(stderr, "%08x%s", w[k], k % 8 == 7 ? "\n" : " ");
            }
            fprintf(stderr, "\nhwperf: entry %u bytes, count %u\n", (unsigned)sizeof(Entry), cnt);
        }
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 > secs) {
            break;
        }
        if (cnt < 256) {
            /* HWPERF_POLL_MS (default 2): the wait between reads. On the N9's one core each read takes CPU from the
               frame being measured (frametl: 10, the ring keeps the events meanwhile [doubt: the microkernel ring's
               size; a read that returns the full 256 means it is behind]) */
            static long poll_ns = -1;
            if (poll_ns < 0) {
                const char *v = getenv("HWPERF_POLL_MS");
                poll_ns = (v ? atol(v) : 2) * 1000000L;
            }
            struct timespec d = { poll_ns / 1000000000L, poll_ns % 1000000000L };
            nanosleep(&d, NULL);
        } else {
            static int full;
            if (!full++)
                fprintf(stderr, "hwperf: a read returned 256 entries: reading slower than the GPU writes\n");
        }
    }
    fprintf(stderr, "hwperf: %llu events\n", (unsigned long long)total);
    fflush(stdout);
    PVRSRVDisconnect(conn);
    return 0;
}
