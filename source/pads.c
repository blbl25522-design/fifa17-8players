// Pad backend: up to 8 pads via Windows.Gaming.Input (Gamepad + raw DualShock 4/DualSense),
// falling back to XInput when WGI is unavailable. Readings are cached by a poller thread.
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <cfgmgr32.h>
#include "pads.h"

typedef struct { uint64_t Timestamp; uint32_t Buttons; uint32_t pad; double LT, RT, LX, LY, RX, RY; } GamepadReading;
typedef struct { double LeftMotor, RightMotor, LeftTrigger, RightTrigger; } GamepadVibration;
typedef void *HSTRW;

static const GUID IID_IGamepadStatics = {0x8BBCE529, 0xD49C, 0x39E9, {0x95, 0x60, 0xE4, 0x7D, 0xDE, 0x96, 0xB7, 0xC8}};
static const GUID IID_IGamepadStatics2 = {0x42676DC5, 0x0856, 0x47C4, {0x92, 0x13, 0xB3, 0x95, 0x50, 0x4C, 0x3A, 0x3C}};
static const GUID IID_IGamepad = {0xBC7BB43C, 0x0A69, 0x3903, {0x9E, 0x9D, 0xA5, 0x0F, 0x86, 0xA4, 0x5D, 0xE5}};
static const GUID IID_IRawStatics = {0xEB8D0792, 0xE95A, 0x4B19, {0xAF, 0xC7, 0x0A, 0x59, 0xF8, 0xBF, 0x75, 0x9E}};
static const GUID IID_IRaw = {0x7CAD6D91, 0xA7E1, 0x4F71, {0x9A, 0x78, 0x33, 0xE9, 0xC5, 0xDF, 0xEA, 0x62}};
static const GUID IID_IRaw2 = {0x43C0C035, 0xBB73, 0x4756, {0xA7, 0x87, 0x3E, 0xD6, 0xBE, 0xA6, 0x17, 0xBD}};
static const GUID IID_IGameController = {0x1BAF6522, 0x5F64, 0x42C5, {0x82, 0x67, 0xB9, 0xFE, 0x22, 0x15, 0xBF, 0xBD}};

typedef HRESULT(WINAPI *PFN_RoInitialize)(int);
typedef HRESULT(WINAPI *PFN_RoGetActivationFactory)(HSTRW, const GUID *, void **);
typedef HRESULT(WINAPI *PFN_WindowsCreateString)(const WCHAR *, UINT32, HSTRW *);
typedef HRESULT(WINAPI *PFN_WindowsDeleteString)(HSTRW);
typedef DWORD(WINAPI *PFN_XInputGetState)(DWORD, void *);
typedef DWORD(WINAPI *PFN_XInputSetState)(DWORD, void *);

#define VT(o) (*(void ***)(o))
#define CALL(o, idx, T) ((T)(VT(o)[idx]))
typedef ULONG(STDMETHODCALLTYPE *FN_Release)(void *);
typedef ULONG(STDMETHODCALLTYPE *FN_AddRef)(void *);
typedef HRESULT(STDMETHODCALLTYPE *FN_QI)(void *, const GUID *, void **);
static void rel(void *o) { if (o) CALL(o, 2, FN_Release)(o); }

typedef struct {
    void *gp;      // IGamepad* (when kind == 1)
    void *raw;     // IRawGameController* (when kind == 2)
    void *ident;   // IUnknown identity for matching across enumerations
    int kind;      // 0 empty, 1 gamepad, 2 raw ds4
    int seen;
    HJPadState st;
    double vibL, vibR;
    int vibDirty;
    // Duplicate filter: virtual pads (ViGEm/Parsec/Steam) that just mirror a real pad are muted.
    UINT16 vid, pid;
    int cand;          // 1 = virtual pad, may be a mirror of a real one
    int gate;          // 0 live, 1 muted
    int latched;       // decision final
    int mirrorHits, indepHits;
    double pend[8];    // press times waiting for evaluation
    int npend;
    double press[8];   // recent press times (ring)
    int npress;
} Slot;

static Slot g_slots[HJ_MAX_PADS];
static CRITICAL_SECTION g_cs;
static volatile LONG g_started;
static volatile int g_useWgi, g_wgiDone, g_pollerRunning;
static PFN_XInputGetState pXGet;
static PFN_XInputSetState pXSet;
static void (*g_log)(const char *, ...);
static volatile int g_ready;

static void *g_gpStatics, *g_gpStatics2, *g_rawStatics;
static PFN_WindowsDeleteString g_delStr;
typedef const WCHAR *(WINAPI *PFN_WindowsGetStringRawBuffer)(HSTRW, UINT32 *);
static PFN_WindowsGetStringRawBuffer g_strBuf;
static int g_vmode;        // 0 auto, 1 always use virtual pads, 2 never use them
static int g_testRealPid;  // testing aid: treat this PID as a real pad

void hj_pads_config(int virtualMode, int testRealPid) { g_vmode = virtualMode; g_testRealPid = testRealPid; }

static double now_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// USB devices whose parent is a root-enumerated bus (ViGEmBus, Parsec...) are virtual.
typedef struct { UINT16 vid, pid; } VidPid;
static VidPid g_virt[64], g_real[64];
static int g_nvirt, g_nreal;

static int hexat(const WCHAR *s, const WCHAR *key, UINT16 *out) {
    const WCHAR *k = wcsstr(s, key);
    if (!k) return 0;
    *out = (UINT16)wcstoul(k + wcslen(key), 0, 16);
    return 1;
}

static void scan_usb(void) {
    g_nvirt = g_nreal = 0;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, NULL, CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS || !len) return;
    WCHAR *buf = (WCHAR *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, len * sizeof(WCHAR));
    if (!buf) return;
    if (CM_Get_Device_ID_ListW(NULL, buf, len, CM_GETIDLIST_FILTER_PRESENT) == CR_SUCCESS) {
        for (WCHAR *id = buf; *id; id += wcslen(id) + 1) {
            if (_wcsnicmp(id, L"USB\\VID_", 8) != 0 || wcsstr(id, L"&MI_")) continue;
            VidPid vp;
            if (!hexat(id, L"VID_", &vp.vid) || !hexat(id, L"PID_", &vp.pid)) continue;
            DEVINST dn, par;
            WCHAR pid[512];
            if (CM_Locate_DevNodeW(&dn, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) continue;
            int virt = 0;
            for (int depth = 0; depth < 8; depth++) { // walk up until a root bus or a real USB hub
                if (CM_Get_Parent(&par, dn, 0) != CR_SUCCESS) break;
                if (CM_Get_Device_IDW(par, pid, 512, 0) != CR_SUCCESS) break;
                if (_wcsnicmp(pid, L"ROOT\\", 5) == 0) { virt = 1; break; }
                if (_wcsnicmp(pid, L"USB\\ROOT_HUB", 12) == 0 || _wcsnicmp(pid, L"PCI\\", 4) == 0) break;
                dn = par;
            }
            if (virt && g_nvirt < 64) g_virt[g_nvirt++] = vp;
            if (!virt && g_nreal < 64) g_real[g_nreal++] = vp;
        }
    }
    HeapFree(GetProcessHeap(), 0, buf);
}
static int in_set(VidPid *set, int n, UINT16 v, UINT16 p) {
    for (int i = 0; i < n; i++) if (set[i].vid == v && set[i].pid == p) return 1;
    return 0;
}

static void logf_(const char *m) { if (g_log) g_log("%s", m); }

static int load_wgi(void) {
    HMODULE c = LoadLibraryW(L"combase.dll");
    if (!c) return 0;
    PFN_RoInitialize roInit = (PFN_RoInitialize)GetProcAddress(c, "RoInitialize");
    PFN_RoGetActivationFactory roGet = (PFN_RoGetActivationFactory)GetProcAddress(c, "RoGetActivationFactory");
    PFN_WindowsCreateString mk = (PFN_WindowsCreateString)GetProcAddress(c, "WindowsCreateString");
    PFN_WindowsDeleteString del = (PFN_WindowsDeleteString)GetProcAddress(c, "WindowsDeleteString");
    if (!roInit || !roGet || !mk || !del) return 0;
    g_delStr = del;
    g_strBuf = (PFN_WindowsGetStringRawBuffer)GetProcAddress(c, "WindowsGetStringRawBuffer");
    roInit(1); // multithreaded
    HSTRW s = 0;
    const WCHAR *n1 = L"Windows.Gaming.Input.Gamepad";
    if (FAILED(mk(n1, (UINT32)wcslen(n1), &s))) return 0;
    HRESULT hr = roGet(s, &IID_IGamepadStatics, &g_gpStatics);
    if (SUCCEEDED(hr)) roGet(s, &IID_IGamepadStatics2, &g_gpStatics2);
    del(s);
    if (FAILED(hr) || !g_gpStatics) return 0;
    const WCHAR *n2 = L"Windows.Gaming.Input.RawGameController";
    if (SUCCEEDED(mk(n2, (UINT32)wcslen(n2), &s))) { roGet(s, &IID_IRawStatics, &g_rawStatics); del(s); }
    return 1;
}

static void *identity(void *o) {
    void *u = 0;
    CALL(o, 0, FN_QI)(o, &IID_IUnknown, &u);
    if (u) rel(u); // keep raw pointer as identity only; objects stay alive via slot refs
    return u;
}

typedef HRESULT(STDMETHODCALLTYPE *FN_GetVec)(void *, void **);
typedef HRESULT(STDMETHODCALLTYPE *FN_GetAt)(void *, UINT32, void **);
typedef HRESULT(STDMETHODCALLTYPE *FN_Size)(void *, UINT32 *);
typedef HRESULT(STDMETHODCALLTYPE *FN_GpRead)(void *, GamepadReading *);
typedef HRESULT(STDMETHODCALLTYPE *FN_GpVib)(void *, GamepadVibration);
typedef HRESULT(STDMETHODCALLTYPE *FN_FromGC)(void *, void *, void **);
typedef HRESULT(STDMETHODCALLTYPE *FN_U16)(void *, UINT16 *);
typedef HRESULT(STDMETHODCALLTYPE *FN_I32)(void *, INT32 *);
typedef HRESULT(STDMETHODCALLTYPE *FN_RawRead)(void *, UINT32, BYTE *, UINT32, INT32 *, UINT32, double *, UINT64 *);

static int find_slot(void *ident) {
    for (int i = 0; i < HJ_MAX_PADS; i++) if (g_slots[i].kind && g_slots[i].ident == ident) return i;
    return -1;
}
static int free_slot(void) {
    for (int i = 0; i < HJ_MAX_PADS; i++) if (!g_slots[i].kind) return i;
    return -1;
}

static void add_or_mark(void *obj, int kind) {
    void *id = identity(obj);
    int i = find_slot(id);
    if (i >= 0) { g_slots[i].seen = 1; rel(obj); return; }
    i = free_slot();
    if (i < 0) { rel(obj); return; }
    memset(&g_slots[i], 0, sizeof(Slot));
    g_slots[i].kind = kind;
    g_slots[i].ident = id;
    g_slots[i].seen = 1;
    if (kind == 1) g_slots[i].gp = obj; else g_slots[i].raw = obj;
    Slot *s = &g_slots[i];
    void *raw = 0;
    if (kind == 2) { raw = obj; CALL(raw, 1, FN_AddRef)(raw); }
    else if (g_rawStatics) {
        void *gc = 0;
        CALL(obj, 0, FN_QI)(obj, &IID_IGameController, &gc);
        if (gc) { CALL(g_rawStatics, 11, FN_FromGC)(g_rawStatics, gc, &raw); rel(gc); }
    }
    char name[96] = "?";
    if (raw) {
        CALL(raw, 10, FN_U16)(raw, &s->vid);
        CALL(raw, 9, FN_U16)(raw, &s->pid);
        void *r2 = 0;
        CALL(raw, 0, FN_QI)(raw, &IID_IRaw2, &r2);
        if (r2) {
            HSTRW h = 0;
            if (SUCCEEDED(CALL(r2, 8, FN_GetVec)(r2, &h)) && h) {
                if (g_strBuf) WideCharToMultiByte(CP_UTF8, 0, g_strBuf(h, 0), -1, name, sizeof name, 0, 0);
                if (g_delStr) g_delStr(h);
            }
            rel(r2);
        }
        rel(raw);
    }
    scan_usb();
    int virt = s->vid == 0x28DE || (in_set(g_virt, g_nvirt, s->vid, s->pid) && !in_set(g_real, g_nreal, s->vid, s->pid));
    if (g_testRealPid && s->pid == g_testRealPid) virt = 0;
    s->cand = virt;
    s->gate = virt ? (g_vmode == 1 ? 0 : 1) : 0;
    if (g_log) g_log("pad slot %d connected (%s) %04X:%04X \"%s\"%s", i, kind == 1 ? "gamepad" : "raw-ds4",
                     s->vid, s->pid, name, virt ? " [virtual]" : "");
}

static void enumerate(void) {
    for (int i = 0; i < HJ_MAX_PADS; i++) g_slots[i].seen = 0;
    void *vec = 0;
    UINT32 n = 0;
    if (SUCCEEDED(CALL(g_gpStatics, 10, FN_GetVec)(g_gpStatics, &vec)) && vec) {
        CALL(vec, 7, FN_Size)(vec, &n);
        for (UINT32 k = 0; k < n; k++) {
            void *g = 0;
            if (SUCCEEDED(CALL(vec, 6, FN_GetAt)(vec, k, &g)) && g) add_or_mark(g, 1);
        }
        rel(vec);
    }
    if (g_rawStatics && g_gpStatics2) {
        vec = 0;
        if (SUCCEEDED(CALL(g_rawStatics, 10, FN_GetVec)(g_rawStatics, &vec)) && vec) {
            n = 0;
            CALL(vec, 7, FN_Size)(vec, &n);
            for (UINT32 k = 0; k < n; k++) {
                void *r = 0;
                if (FAILED(CALL(vec, 6, FN_GetAt)(vec, k, &r)) || !r) continue;
                UINT16 vid = 0;
                CALL(r, 10, FN_U16)(r, &vid);
                void *gc = 0, *asGp = 0;
                CALL(r, 0, FN_QI)(r, &IID_IGameController, &gc);
                if (gc) { CALL(g_gpStatics2, 6, FN_FromGC)(g_gpStatics2, gc, &asGp); rel(gc); }
                if (asGp) { rel(asGp); rel(r); continue; } // already listed as a Gamepad
                if (vid == 0x054C) add_or_mark(r, 2); else rel(r);
            }
            rel(vec);
        }
    }
    for (int i = 0; i < HJ_MAX_PADS; i++) {
        if (g_slots[i].kind && !g_slots[i].seen) {
            if (g_log) g_log("pad slot %d disconnected", i);
            rel(g_slots[i].gp); rel(g_slots[i].raw);
            memset(&g_slots[i], 0, sizeof(Slot));
        }
    }
}

static SHORT axis16(double v) { // -1..1 -> -32768..32767
    if (v > 1) v = 1; if (v < -1) v = -1;
    int x = (int)(v * 32767.0);
    return (SHORT)x;
}
static BYTE trig8(double v) { if (v < 0) v = 0; if (v > 1) v = 1; return (BYTE)(v * 255.0 + 0.5); }

static void read_gamepad(Slot *s) {
    GamepadReading r;
    memset(&r, 0, sizeof r);
    if (FAILED(CALL(s->gp, 8, FN_GpRead)(s->gp, &r))) return;
    uint32_t b = r.Buttons, x = 0;
    if (b & 1) x |= HJ_START; if (b & 2) x |= HJ_BACK;
    if (b & 4) x |= HJ_A; if (b & 8) x |= HJ_B; if (b & 16) x |= HJ_X; if (b & 32) x |= HJ_Y;
    if (b & 64) x |= HJ_UP; if (b & 128) x |= HJ_DOWN; if (b & 256) x |= HJ_LEFT; if (b & 512) x |= HJ_RIGHT;
    if (b & 1024) x |= HJ_LB; if (b & 2048) x |= HJ_RB; if (b & 4096) x |= HJ_LTHUMB; if (b & 8192) x |= HJ_RTHUMB;
    HJPadState n;
    n.buttons = (WORD)x; n.lt = trig8(r.LT); n.rt = trig8(r.RT);
    n.lx = axis16(r.LX); n.ly = axis16(r.LY); n.rx = axis16(r.RX); n.ry = axis16(r.RY);
    n.connected = 1;
    n.packet = s->st.packet + (memcmp(&n, &s->st, offsetof(HJPadState, packet)) != 0);
    s->st = n;
    if (s->vibDirty) {
        GamepadVibration v = {s->vibL, s->vibR, 0, 0};
        CALL(s->gp, 7, FN_GpVib)(s->gp, v);
        s->vibDirty = 0;
    }
}

static void read_raw_ds4(Slot *s) {
    BYTE btn[32] = {0};
    INT32 sw[4] = {0};
    double ax[16] = {0};
    UINT64 ts = 0;
    INT32 nb = 0, ns = 0, na = 0;
    CALL(s->raw, 7, FN_I32)(s->raw, &nb);
    CALL(s->raw, 11, FN_I32)(s->raw, &ns);
    CALL(s->raw, 6, FN_I32)(s->raw, &na);
    if (nb > 32) nb = 32; if (ns > 4) ns = 4; if (na > 16) na = 16;
    if (FAILED(CALL(s->raw, 13, FN_RawRead)(s->raw, nb, btn, ns, sw, na, ax, &ts))) return;
    WORD x = 0;
    if (btn[0]) x |= HJ_X; if (btn[1]) x |= HJ_A; if (btn[2]) x |= HJ_B; if (btn[3]) x |= HJ_Y;
    if (btn[4]) x |= HJ_LB; if (btn[5]) x |= HJ_RB;
    if (btn[8]) x |= HJ_BACK; if (btn[9]) x |= HJ_START; if (btn[10]) x |= HJ_LTHUMB; if (btn[11]) x |= HJ_RTHUMB;
    if (ns > 0) {
        static const WORD dp[9] = {0, HJ_UP, HJ_UP | HJ_RIGHT, HJ_RIGHT, HJ_DOWN | HJ_RIGHT, HJ_DOWN, HJ_DOWN | HJ_LEFT, HJ_LEFT, HJ_UP | HJ_LEFT};
        if (sw[0] >= 0 && sw[0] <= 8) x |= dp[sw[0]];
    }
    HJPadState n;
    memset(&n, 0, sizeof n);
    n.buttons = x;
    // HID order X,Y,Z,Rx,Ry,Rz = LX, LY, RX, L2, R2, RY. WGI raw axes are 0..1 with Y down.
    if (na >= 6) {
        n.lx = axis16(ax[0] * 2 - 1); n.ly = axis16(1 - ax[1] * 2);
        n.rx = axis16(ax[2] * 2 - 1); n.ry = axis16(1 - ax[5] * 2);
        n.lt = trig8(ax[3]); n.rt = trig8(ax[4]);
    }
    if (btn[6] && n.lt < 128) n.lt = 255;
    if (btn[7] && n.rt < 128) n.rt = 255;
    n.connected = 1;
    n.packet = s->st.packet + (memcmp(&n, &s->st, offsetof(HJPadState, packet)) != 0);
    s->st = n;
}

static void note_press(Slot *s, WORD oldb, WORD newb, double t) {
    if (!(newb & ~oldb)) return;
    s->press[s->npress++ & 7] = t;
    if (s->cand && !s->latched && s->npend < 8) s->pend[s->npend++] = t;
}

// A virtual pad whose presses coincide with a real pad's presses is a copy made by a remapper
// (PadSwitch, Pads8, DS4Windows...). Decide from its first presses, then keep the decision.
static void update_gates(double t) {
    int anyReal = 0;
    for (int i = 0; i < HJ_MAX_PADS; i++) if (g_slots[i].kind && !g_slots[i].cand) anyReal = 1;
    for (int i = 0; i < HJ_MAX_PADS; i++) {
        Slot *v = &g_slots[i];
        if (!v->kind || !v->cand) continue;
        if (g_vmode == 1) { v->gate = 0; continue; }
        if (g_vmode == 2) { v->gate = 1; continue; }
        if (v->latched) continue;
        if (!anyReal) { v->gate = 0; v->npend = 0; continue; }
        int k = 0;
        for (int e = 0; e < v->npend; e++) {
            double pt = v->pend[e];
            if (t - pt < 60) { v->pend[k++] = pt; continue; } // wait for the real pad's side
            int hit = 0;
            for (int j = 0; j < HJ_MAX_PADS && !hit; j++) {
                Slot *r = &g_slots[j];
                if (!r->kind || r->cand) continue;
                int n = r->npress < 8 ? r->npress : 8;
                for (int q = 0; q < n; q++) if (r->press[q] > pt - 45 && r->press[q] < pt + 45) { hit = 1; break; }
            }
            if (hit) v->mirrorHits++; else v->indepHits++;
            int was = v->gate;
            v->gate = v->indepHits > v->mirrorHits ? 0 : 1;
            if (v->mirrorHits >= 2 || v->indepHits >= 2) v->latched = 1;
            if (g_log && (was != v->gate || v->latched))
                g_log("pad slot %d: %s (copies %d, own %d)%s", i, v->gate ? "copy of a real pad, ignored" : "own player",
                      v->mirrorHits, v->indepHits, v->latched ? ", final" : "");
            if (v->latched) { k = 0; break; }
        }
        v->npend = k;
    }
}

static DWORD WINAPI poller(LPVOID p) {
    (void)p;
    g_pollerRunning = 1;
    g_useWgi = load_wgi(); g_wgiDone = 1;
    if (g_log) g_log("pad backend: %s", g_useWgi ? "Windows.Gaming.Input" : "XInput fallback");
    DWORD lastEnum = 0, t0 = GetTickCount();
    for (;;) {
        if (g_useWgi) {
            DWORD now = GetTickCount();
            EnterCriticalSection(&g_cs);
            // WGI lists pads only some time after start: re-check every 50 ms for the first 10 s, then every second.
            if (now - lastEnum > (now - t0 < 10000 ? 50u : 1000u) || lastEnum == 0) {
                enumerate(); lastEnum = now;
                if (!g_ready) for (int i = 0; i < HJ_MAX_PADS; i++) if (g_slots[i].kind) { g_ready = 1; if (g_log) g_log("pads listed %lu ms after start", now - t0); break; }
            }
            double t = now_ms();
            for (int i = 0; i < HJ_MAX_PADS; i++) {
                WORD ob = g_slots[i].st.buttons;
                if (g_slots[i].kind == 1) read_gamepad(&g_slots[i]);
                else if (g_slots[i].kind == 2) read_raw_ds4(&g_slots[i]);
                if (g_slots[i].kind) note_press(&g_slots[i], ob, g_slots[i].st.buttons, t);
            }
            update_gates(t);
            LeaveCriticalSection(&g_cs);
        }
        Sleep(2);
    }
    return 0;
}

// Blocks until WGI has listed at least one pad (or `ms` passed), so the game's startup scan sees the pads.
// Returns -1 without waiting while the poller thread has not started (the caller may hold the loader lock).
int hj_pads_wait_ready(int ms) {
    if (!g_pollerRunning) return -1;
    DWORD t = GetTickCount();
    while (!g_ready && (int)(GetTickCount() - t) < ms && !(g_wgiDone && !g_useWgi)) Sleep(10);
    return g_ready;
}

void hj_pads_start(void (*logger)(const char *, ...)) {
    if (InterlockedExchange(&g_started, 1)) return;
    g_log = logger;
    InitializeCriticalSection(&g_cs);
    // Load the SYSTEM XInput by full path: this mod is itself named xinput*.dll in the game folder.
    WCHAR sp[MAX_PATH]; GetSystemDirectoryW(sp, MAX_PATH); lstrcatW(sp, L"\\xinput1_4.dll");
    HMODULE x = LoadLibraryW(sp);
    if (x) { pXGet = (PFN_XInputGetState)GetProcAddress(x, "XInputGetState"); pXSet = (PFN_XInputSetState)GetProcAddress(x, "XInputSetState"); }
    CloseHandle(CreateThread(0, 0, poller, 0, 0, 0));
}

int hj_pads_using_wgi(void) { return g_useWgi; }

int hj_pad_get(int i, HJPadState *out) {
    memset(out, 0, sizeof *out);
    if (i < 0 || i >= HJ_MAX_PADS) return 0;
    if (!g_useWgi) {
        if (i >= 4 || !pXGet) return 0;
        BYTE xs[16];
        if (pXGet(i, xs) != 0) return 0;
        out->packet = *(DWORD *)xs;
        memcpy(&out->buttons, xs + 4, 12);
        out->connected = 1;
        return 1;
    }
    EnterCriticalSection(&g_cs);
    if (g_slots[i].kind && !g_slots[i].gate) *out = g_slots[i].st;
    LeaveCriticalSection(&g_cs);
    return out->connected;
}

int hj_pad_rumble(int i, WORD left, WORD right) {
    if (i < 0 || i >= HJ_MAX_PADS) return 0;
    if (!g_useWgi) {
        if (i >= 4 || !pXSet) return 0;
        WORD v[2] = {left, right};
        return pXSet(i, v) == 0;
    }
    EnterCriticalSection(&g_cs);
    int ok = g_slots[i].kind == 1 && !g_slots[i].gate;
    if (ok) { g_slots[i].vibL = left / 65535.0; g_slots[i].vibR = right / 65535.0; g_slots[i].vibDirty = 1; }
    LeaveCriticalSection(&g_cs);
    return ok;
}
