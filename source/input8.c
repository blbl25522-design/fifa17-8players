// input8.c - stage 8.1 (dev/v8): widen the game's input module and input manager from 7 to 8 controllers.
// Included from f17_8.c. Off unless F17_8.ini [F17_8] Input8=1 (and ExtraPads >= 2).
//
// Static input state (all addresses exe-relative, FIFA 17 build of the dump):
//   O  = 4B9B2D0  outer object: +0 manager ptr, +8 wrapper, +0x10 byte, +0x14 module M
//   M  = 4B9B2E4  +0 byte flag, +4 slots[7] (0xACC each: 10 events of 0x114 + count at +0xAC8),
//                 +0x4B98 evbuf[7] (0x114 each), then the tail (two events, min-count, a 7-dword
//                 device-state array at O+0x5564, an object at O+0x5580).
//   T  = 4B9B0E8  per-controller listener filter, 7 qwords (entry 7 would be the global at 4B9B120).
// Slot 7 cannot fit in place (it would cover evbuf and the tail), so:
//   * a new block N holds +0 flag, +4 slots[8], +0x5664 evbuf[8]; every access to slots/evbuf is moved to N;
//   * the tail stays where it is (nothing that touches it is changed, except the min-count writer below);
//   * T is moved to an 8-entry table and the 7-dword array to an 8-dword one, both in N's allocation;
//   * the input manager (0x78 bytes, devices at +8 + i*8) is allocated 0x90 so device 7 (+0x40) and the
//     x-array entry 7 (+0x88) fit; all its 7-loops become 8-loops;
//   * the device list built on the stack by the manager ctor gets an 8th entry (pre_sort makes it pad 7).
// Everything is verified first and applied only if every site matches (all or nothing), and only while the
// input manager has not been created yet.

#define I8_EVBUF 0x5664
#define I8_SIZE  0x5F04
// g_input8 (declared in f17_8.c): 1 once applied
static BYTE *g_in8;             // N
static BYTE *g_in8Tab;          // 8 qwords (listener filter)
static DWORD *g_in8Arr;         // 8 dwords (device state, was O+0x5564)
typedef void (WINAPI *CsFn)(void *);

static void *alloc_near_size(BYTE *target, SIZE_T size) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    ULONG_PTR gran = si.dwAllocationGranularity;
    for (ULONG_PTR off = 0x1000000; off < 0x70000000; off += gran * 16) {
        BYTE *cand[2] = {target - off, target + off};
        for (int k = 0; k < 2; k++) {
            ULONG_PTR a = (ULONG_PTR)cand[k] & ~(gran - 1);
            void *p = VirtualAlloc((void *)a, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (p) {
                LONGLONG d = (BYTE *)p - target;
                if (d > -0x70000000LL && d < 0x70000000LL) return p;
                VirtualFree(p, 0, MEM_RELEASE);
            }
        }
    }
    return 0;
}

// exe+7362bc0 replacement: min of the slot counts -> M+0x554C, under the input lock.
static void input8_mincount(void) {
    void *cs = g_base + 0x4B9B2A8;
    CsFn enter = *(CsFn *)(g_base + 0x8E21148), leave = *(CsFn *)(g_base + 0x8E211B0);
    enter(cs);
    DWORD m = *(DWORD *)(g_in8 + 4 + 0xAC8);
    for (int i = 1; i < 8; i++) { DWORD c = *(DWORD *)(g_in8 + 4 + i * 0xACC + 0xAC8); if (c < m) m = c; }
    *(DWORD *)(g_base + 0x4BA0830) = m;
    leave(cs);
}

// exe+73654c0 replacement (rcx = O): poll the 8 manager devices into the 8 slots of N.
typedef void (*I8StateFn)(DWORD *arr, void *mgr);
typedef void *(*I8GetEvFn)(void *mgr, BYTE *buf, int idx);
typedef void (*I8PushFn)(BYTE *slot, void *ev);
static unsigned char input8_pump(BYTE *o) {
    void *mgr = *(void **)o;
    ((I8StateFn)(g_base + 0x73653A0))(g_in8Arr, mgr);
    (*(void (***)(void *))mgr)[1](mgr);
    unsigned char r = 1, cl = 0;
    for (int i = 0; i < 8; i++) {
        __attribute__((aligned(16))) BYTE buf[0x140];
        void *ev = ((I8GetEvFn)(g_base + 0x7362EE0))(mgr, buf, i);
        BYTE *slot = g_in8 + 4 + i * 0xACC;
        int dl = 0;
        if (*(DWORD *)(slot + 0xAC8) < 10) { ((I8PushFn)(g_base + 0x7365E60))(slot, ev); dl = 1; }
        cl = dl ? r : 0; r = cl;
    }
    return cl;
}

typedef struct { DWORD rva; const char *orig; int off, len; DWORD oldTarget; int kind; DWORD val; const char *what; } I8Patch;
enum { I8_IMM, I8_RIP_N, I8_ABS_TAB };   // IMM: write val (len bytes) at off; RIP_N: rip disp -> N+val; ABS_TAB: disp32 -> tab-base
static const I8Patch g_in8Patches[] = {
    {0x7362B1F, "4881C1984B0000", 3, 4, 0, I8_IMM, I8_EVBUF, "pump: evbuf clear base"},
    {0x7362B26, "458D807D653C6F", 3, 4, 0, I8_IMM, 0x6F3C6691, "pump: evbuf clear 0x78c->0x8a0"},
    {0x7362B3E, "8D801644CF93", 2, 4, 0, I8_IMM, 0x6F3CFAF1, "pump: idx = n (no /7)"},
    {0x7362B6E, "488D8E984B0000", 3, 4, 0, I8_IMM, I8_EVBUF, "pump: evbuf arg"},
    {0x7362B92, "83FB07", 2, 1, 0, I8_IMM, 8, "pump: slot loop 7->8"},
    {0x7362C4A, "458D9BF85D0019", 3, 4, 0, I8_IMM, 0x19005DF9, "slot drain loop 7->8"},
    {0x7363CFD, "488D0D", 3, 4, 0x4B9B2E4, I8_RIP_N, 0, "dispatch: pump(M) -> N"},
    {0x7363D21, "4C8D0D", 3, 4, 0x4B9FE7C, I8_RIP_N, I8_EVBUF, "dispatch: evbuf"},
    {0x7363DC6, "498B8CC4E8B0B904", 4, 4, 0, I8_ABS_TAB, 0, "dispatch: listener filter A"},
    {0x7363EA3, "498B94C6E8B0B904", 4, 4, 0, I8_ABS_TAB, 0, "dispatch: listener filter B"},
    {0x7363F14, "4183FD07", 3, 1, 0, I8_IMM, 8, "dispatch: loop 7->8"},
    {0x7363F1F, "4C8D0D", 3, 4, 0x4B9FE7C, I8_RIP_N, I8_EVBUF, "dispatch: evbuf (loop)"},
    {0x7364048, "C605", 2, 4, 0x4B9B2E4, I8_RIP_N, 0, "dispatch: flag clear"},   /* rip end includes imm8 */
    {0x7364051, "41B88C070000", 2, 4, 0, I8_IMM, 0x8A0, "dispatch: evbuf clear size"},
    {0x7364057, "488D0D", 3, 4, 0x4B9FE7C, I8_RIP_N, I8_EVBUF, "dispatch: evbuf clear base"},
    {0x7364691, "488D0D", 3, 4, 0x4B9B2E4, I8_RIP_N, 0, "drain(M) -> N"},
    {0x736438F, "BA78000000", 1, 4, 0, I8_IMM, 0x90, "manager alloc 0x78->0x90"},
    {0x7361637, "83FF07", 2, 1, 0, I8_IMM, 8, "manager ctor: default devices 7->8 (a)"},
    {0x7361713, "83FF07", 2, 1, 0, I8_IMM, 8, "manager ctor: default devices 7->8 (b)"},
    {0x7361777, "4183FE07", 3, 1, 0, I8_IMM, 8, "manager ctor: device log 7->8"},
    {0x7361C53, "8DBFF85DB93C", 2, 4, 0, I8_IMM, 0x3CB95DF9, "manager dtor 7->8"},
    {0x7363C66, "83FB07", 2, 1, 0, I8_IMM, 8, "manager find device 7->8"},
    {0x736455D, "83FF07", 2, 1, 0, I8_IMM, 8, "manager device scan 7->8"},
    {0x73653E1, "83FB07", 2, 1, 0, I8_IMM, 8, "device states 7->8 (a)"},
    {0x73653EC, "83FF07", 2, 1, 0, I8_IMM, 8, "device states 7->8 (b)"},
    {0x7365412, "83FB07", 2, 1, 0, I8_IMM, 8, "device states 7->8 (c)"},
    {0x7365466, "83FF07", 2, 1, 0, I8_IMM, 8, "device states 7->8 (d)"},
    {0x7365496, "83FB07", 2, 1, 0, I8_IMM, 8, "device states 7->8 (e)"},
};
static const int g_in8Len[] = {7, 7, 6, 7, 3, 7, 7, 7, 8, 8, 4, 7, 7, 6, 7, 7, 5, 3, 3, 4, 6, 3, 3, 3, 3, 3, 3, 3};

static int i8_rip_target_ok(const I8Patch *p, int insLen) {
    BYTE *ins = g_base + p->rva;
    return (DWORD)(ins + insLen + *(int *)(ins + p->off) - g_base) == p->oldTarget;
}

static void install_input8(void) {
    if (!GetPrivateProfileIntA("F17_8", "Input8", 0, g_ini)) return;
    if (g_extraPads < 2) { f17_log("input8: needs ExtraPads >= 2; not applied"); return; }
    if (*(void **)(g_base + 0x4B9B048) || *(void **)(g_base + 0x4B9B2D0)) {
        f17_log("input8: input manager already created; not applied (7-pad input kept)"); return;
    }
    int n = sizeof g_in8Patches / sizeof g_in8Patches[0], bad = 0;
    for (int i = 0; i < n; i++) {
        const I8Patch *p = &g_in8Patches[i];
        int ok = bytes_eq(g_base + p->rva, p->orig);
        if (ok && p->kind == I8_RIP_N) ok = i8_rip_target_ok(p, g_in8Len[i]);
        if (!ok) { bad++; f17_log("input8: site %s (exe+%lx) unexpected", p->what, p->rva); }
    }
    BYTE *mc = g_base + 0x7362BC0, *pu = g_base + 0x73654C0, *cv = g_base + 0x7360CD1;
    if (!bytes_eq(mc, "4883EC28488D0D")) { bad++; f17_log("input8: min-count fn unexpected"); }
    if (!bytes_eq(pu, "48895C24104889742418574881EC40010000")) { bad++; f17_log("input8: pump fn unexpected"); }
    if (!bytes_eq(cv, "C744055003000000FFC64863C648C1E005")) { bad++; f17_log("input8: device list site unexpected"); }
    if (bad) { f17_log("input8: %d site(s) unexpected; nothing applied", bad); return; }

    BYTE *blk = alloc_near_size(g_base + 0x7364000, 0x7000);
    BYTE *cave = alloc_near(cv);
    if (!blk || !cave) { f17_log("input8: no memory near the exe; not applied"); return; }
    g_in8 = blk; g_in8Tab = blk + 0x6000; g_in8Arr = (DWORD *)(blk + 0x6100);
    LONGLONG tabd = g_in8Tab - g_base;
    if (tabd < -0x7FFFFFFFLL || tabd > 0x7FFFFFFFLL) { f17_log("input8: table out of reach; not applied"); return; }
    // construct N the way the game's ctors do (slot ctor 7360b00 -> event ctor 7361870: +0x110 = -1)
    for (int s = 0; s < 8; s++)
        for (int e = 0; e < 10; e++) *(int *)(blk + 4 + s * 0xACC + e * 0x114 + 0x110) = -1;
    for (int e = 0; e < 8; e++) *(int *)(blk + I8_EVBUF + e * 0x114 + 0x110) = -1;

    // device-list cave: original entry 6 (kind 3), then an 8th entry (kind 1 = pad, pre_sort fills it in)
    BYTE *c = cave; static const BYTE cc[] = {
        0xC7, 0x44, 0x05, 0x50, 0x03, 0x00, 0x00, 0x00,        // mov dword [rbp+rax+0x50], 3   (original)
        0xFF, 0xC6,                                            // inc esi
        0x8B, 0xC6, 0x48, 0xC1, 0xE0, 0x05,                    // mov eax, esi ; shl rax, 5
        0xC7, 0x44, 0x05, 0x50, 0x01, 0x00, 0x00, 0x00,        // kind 1
        0x89, 0x74, 0x05, 0x54,                                // idx = esi
        0x48, 0xC7, 0x44, 0x05, 0x58, 0x07, 0x00, 0x00, 0x00,  // dev = 7
        0x89, 0x74, 0x05, 0x60,                                // x = esi
        0x48, 0xC7, 0x44, 0x05, 0x64, 0xFF, 0xFF, 0xFF, 0xFF,  // -1
        0xFF, 0xC6, 0x48, 0x63, 0xC6, 0x48, 0xC1, 0xE0, 0x05}; // inc esi ; movsxd rax, esi ; shl rax, 5 (original)
    memcpy(c, cc, sizeof cc); c += sizeof cc;
    c[0] = 0xFF; c[1] = 0x25; *(DWORD *)(c + 2) = 0; *(void **)(c + 6) = cv + 17;

    int done = 0;
    for (int i = 0; i < n; i++) {
        const I8Patch *p = &g_in8Patches[i]; BYTE *ins = g_base + p->rva; BYTE buf[4];
        if (p->kind == I8_IMM) { memcpy(buf, &p->val, 4); }
        else if (p->kind == I8_RIP_N) { int d = (int)((blk + p->val) - (ins + g_in8Len[i])); memcpy(buf, &d, 4); }
        else { int d = (int)tabd; memcpy(buf, &d, 4); }
        if (write_mem(ins + p->off, buf, p->len)) done++; else f17_log("input8: FAILED %s", p->what);
    }
    BYTE j[17] = {0xFF, 0x25, 0, 0, 0, 0};
    *(void **)(j + 6) = (void *)input8_mincount; done += write_mem(mc, j, 14);
    *(void **)(j + 6) = (void *)input8_pump; done += write_mem(pu, j, 14);
    *(void **)(j + 6) = cave; j[14] = j[15] = j[16] = 0x90; done += write_mem(cv, j, 17);
    g_input8 = done == n + 3;
    f17_log("input8: %d/%d patches applied, block %p, table %p -> 8 input slots %s", done, n + 3, blk, g_in8Tab,
            g_input8 ? "ON" : "INCOMPLETE");
}
