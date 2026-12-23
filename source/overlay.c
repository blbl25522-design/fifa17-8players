// overlay.c: our own Side Select panel for up to 7 players (6 pads + keyboard), drawn over the game's
// 5-row Side Select screen. Included from f17_8.c (shares its statics).
//  - Screen detection: SideSelectDP lifetime (base DP ctor exe+80d6700 with name "SideSelectDP" in r8,
//    SideSelectDP vtable exe+3b51ef8 slot 0 = destructor).
//  - Drawing: IDXGISwapChain::Present vtable hook, coloured quads on the game's own D3D11 device.
//  - Sides: kept here; the controller manager's records (side at rec+0x10) follow them (SetSide hook + writer).
#include <d3d11.h>
#include <d3dcompiler.h>

#define RVA_DP_BASE_CTOR 0x80D6700

static volatile LONG g_badIdx;
static BYTE *volatile g_ssObj;           // live SideSelectDP, 0 when the screen is gone
static volatile int g_sideEnforce;       // 1 once our panel has been shown: CM sides follow g_sides
#define OV_N 8
static volatile int g_sides[OV_N] = {0, -1, -1, -1, -1, -1, -1, -1};   // per CM record: -1 none, 0 HOME, 1 AWAY
static int g_recPad[OV_N] = {0, 1, 2, 3, -1, 4, 5, 7};         // CM record -> XInput index (-1 keyboard)
static const char *g_recName[OV_N] = {"P1", "P2", "P3", "P4", "KB", "P5", "P6", "P8"};
static void ov_kbd_is_pad(void) { g_recPad[4] = 6; g_recName[4] = "P7"; }

// ---------------------------------------------------------------- screen lifetime (asm stubs, no arg loss)
static volatile ULONG_PTR g_dpRing[65];   // [0] = count, [1..64] = last DP names
static BYTE *g_stubPage; static int g_stubUsed;
static BYTE *stub_alloc(int n) {
    if (!g_stubPage) g_stubPage = VirtualAlloc(0, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_stubPage || g_stubUsed + n > 0x1000) return 0;
    BYTE *p = g_stubPage + g_stubUsed; g_stubUsed += (n + 15) & ~15; return p;
}
static BYTE *emit_jmp_abs(BYTE *p, void *to) { p[0] = 0xFF; p[1] = 0x25; *(DWORD *)(p + 2) = 0; *(void **)(p + 6) = to; return p + 14; }

static DWORD WINAPI ssdp_hook_thread(LPVOID unused) {
    (void)unused;
    BYTE *site = g_base + RVA_DP_BASE_CTOR;
    int t;
    for (t = 0; t < 1200; t++) { if (readable(site) && bytes_eq(site, "48894C2408574883EC3048C7442420FEFFFFFF")) break; Sleep(100); }
    if (t == 1200) { f17_log("overlay: DP ctor bytes never matched; side panel off"); return 0; }
    // Stub at the generic data-provider ctor (rcx obj, rdx parent, r8 name). Every screen change creates a
    // "ScreenDP"; Side Select then creates "SideSelectDP". So: SideSelectDP -> g_ssObj = obj, ScreenDP -> 0.
    // Names are compared as text (the game keeps several copies of each string). Also logs names (debug ring).
    BYTE *s = stub_alloc(160), *p = s; if (!s) return 0;
    *p++ = 0x48; *p++ = 0xB8; *(void **)p = (void *)g_dpRing; p += 8;    // mov rax,&g_dpRing
    *p++ = 0x41; *p++ = 0xBA; *(DWORD *)p = 1; p += 4;                    // mov r10d,1
    *p++ = 0xF0; *p++ = 0x4C; *p++ = 0x0F; *p++ = 0xC1; *p++ = 0x10;     // lock xadd [rax],r10
    *p++ = 0x41; *p++ = 0x83; *p++ = 0xE2; *p++ = 0x3F;                  // and r10d,63
    *p++ = 0x4E; *p++ = 0x89; *p++ = 0x44; *p++ = 0xD0; *p++ = 0x08;     // mov [rax+r10*8+8],r8
    BYTE *j1, *j2, *j3, *j4, *j5, *j6;
    *p++ = 0x48; *p++ = 0xB8; memcpy(p, "SideSele", 8); p += 8;           // mov rax,"SideSele"
    *p++ = 0x49; *p++ = 0x39; *p++ = 0x00;                               // cmp [r8], rax
    *p++ = 0x75; j1 = p++;                                               // jne screen
    *p++ = 0xB8; memcpy(p, "ctDP", 4); p += 4;                           // mov eax,"ctDP"
    *p++ = 0x41; *p++ = 0x39; *p++ = 0x40; *p++ = 0x08;                  // cmp [r8+8], eax
    *p++ = 0x75; j2 = p++;
    *p++ = 0x41; *p++ = 0x80; *p++ = 0x78; *p++ = 0x0C; *p++ = 0x00;     // cmp byte [r8+12], 0
    *p++ = 0x75; j3 = p++;
    *p++ = 0x48; *p++ = 0xB8; *(void **)p = (void *)&g_ssObj; p += 8;
    *p++ = 0x48; *p++ = 0x89; *p++ = 0x08;                               // mov [rax], rcx
    *p++ = 0xEB; j4 = p++;                                               // jmp out
    BYTE *screen = p;
    *p++ = 0x48; *p++ = 0xB8; memcpy(p, "ScreenDP", 8); p += 8;           // mov rax,"ScreenDP"
    *p++ = 0x49; *p++ = 0x39; *p++ = 0x00;                               // cmp [r8], rax
    *p++ = 0x75; j5 = p++;
    *p++ = 0x41; *p++ = 0x80; *p++ = 0x78; *p++ = 0x08; *p++ = 0x00;     // cmp byte [r8+8], 0
    *p++ = 0x75; j6 = p++;
    *p++ = 0x48; *p++ = 0xB8; *(void **)p = (void *)&g_ssObj; p += 8;
    *p++ = 0x48; *p++ = 0x83; *p++ = 0x20; *p++ = 0x00;                  // and qword [rax], 0
    BYTE *jmpAt = p; p += 14;
    *j1 = (BYTE)(screen - (j1 + 1)); *j2 = (BYTE)(screen - (j2 + 1)); *j3 = (BYTE)(screen - (j3 + 1));
    *j4 = (BYTE)(jmpAt - (j4 + 1)); *j5 = (BYTE)(jmpAt - (j5 + 1)); *j6 = (BYTE)(jmpAt - (j6 + 1));
    void *tramp = hook(site, 19, s);
    if (!tramp) { f17_log("overlay: DP ctor hook FAILED"); return 0; }
    emit_jmp_abs(jmpAt, tramp);
    FlushInstructionCache(GetCurrentProcess(), s, 160);
    f17_log("overlay: screen hook ok");
    return 0;
}

// ---------------------------------------------------------------- side logic
static int g_prevDir[OV_N];
static int ov_record_count(void) { BYTE *cm = g_cmObj; int n = cm ? *(int *)(cm + g_cmCntOff) : 0; return n < 0 ? 0 : n > g_cmMax ? g_cmMax : n; }
static int ov_present(int r) {
    if (r >= ov_record_count()) return 0;
    if (g_recPad[r] < 0) return 1;
    HJPadState p; return hj_pad_get(g_recPad[r], &p);
}
static void ov_input(void) {
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    int fg = pid == GetCurrentProcessId();
    for (int r = 0; r < OV_N; r++) {
        int dir = 0, conn;
        if (g_recPad[r] >= 0) {
            HJPadState p; conn = hj_pad_get(g_recPad[r], &p) && r < ov_record_count();
            if (conn) {
                int lx = p.lx, held = g_prevDir[r] != 0;
                if ((p.buttons & 0x0004) || lx < (held ? -9000 : -20000)) dir = -1;
                else if ((p.buttons & 0x0008) || lx > (held ? 9000 : 20000)) dir = 1;
            }
        } else {
            conn = r < ov_record_count();
            if (conn && fg) dir = (GetAsyncKeyState(VK_LEFT) & 0x8000) ? -1 : (GetAsyncKeyState(VK_RIGHT) & 0x8000) ? 1 : 0;
        }
        if (!conn) { if (g_sides[r] != -1) f17_log("side: %s left (disconnected)", g_recName[r]); g_sides[r] = -1; g_prevDir[r] = 0; continue; }
        if (dir && dir != g_prevDir[r]) {
            int s = g_sides[r];
            if (dir < 0) s = s == 1 ? -1 : 0; else s = s == 0 ? -1 : 1;
            if (s != g_sides[r]) { g_sides[r] = s; f17_log("side: %s -> %s", g_recName[r], s == 0 ? "HOME" : s == 1 ? "AWAY" : "none"); }
        }
        g_prevDir[r] = dir;
    }
}
static void ov_apply_side(int id, int *side) { if (g_sideEnforce && id >= 0 && id < OV_N) *side = g_sides[id]; }
static DWORD WINAPI side_writer_thread(LPVOID unused) {
    (void)unused;
    for (;;) {
        Sleep(20);
        BYTE *cm = g_cmObj;
        if (!g_sideEnforce || !cm) continue;
        int n = ov_record_count();
        for (int r = 0; r < n; r++) { volatile int *s = (int *)(cm + 0x40 + r * 0x20); if (*s != g_sides[r]) *s = g_sides[r]; }
    }
}

// ---------------------------------------------------------------- drawing
typedef struct { float x, y; DWORD c; } OvVert;
#define OV_MAXV 60000
static ID3D11Device *g_ovDev; static ID3D11VertexShader *g_ovVS; static ID3D11PixelShader *g_ovPS;
static ID3D11InputLayout *g_ovIL; static ID3D11Buffer *g_ovVB; static ID3D11BlendState *g_ovBS;
static ID3D11RasterizerState *g_ovRS; static ID3D11DepthStencilState *g_ovDS; static int g_ovBroken;
static OvVert *g_ovV; static int g_ovN; static float g_ovW, g_ovH;

static const BYTE g_font[][8] = {   // char, 7 rows of 5 bits
    {' ', 0, 0, 0, 0, 0, 0, 0},
    {'A', 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {'B', 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    {'C', 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {'D', 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},
    {'E', 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {'F', 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    {'G', 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {'H', 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {'I', 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {'J', 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    {'K', 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {'L', 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    {'M', 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {'N', 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
    {'O', 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {'P', 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    {'Q', 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {'R', 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    {'S', 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {'T', 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {'U', 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {'V', 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    {'W', 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {'X', 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    {'Y', 0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04}, {'Z', 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    {'0', 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {'1', 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {'2', 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {'3', 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {'4', 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {'5', 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {'6', 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {'7', 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {'8', 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {'9', 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {':', 0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0}, {'/', 0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    {'-', 0, 0, 0, 0x1F, 0, 0, 0}, {'.', 0, 0, 0, 0, 0, 0x0C, 0x0C},
    {'(', 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, {')', 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {'<', 0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, {'>', 0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
    {'!', 0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04}, {'+', 0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0},
};
static const BYTE *glyph(char c) {
    if (c >= 'a' && c <= 'z') c -= 32;
    for (unsigned i = 0; i < sizeof g_font / sizeof g_font[0]; i++) if (g_font[i][0] == (BYTE)c) return g_font[i] + 1;
    return g_font[0] + 1;
}
#define RGBA(r, g, b, a) ((DWORD)(r) | ((DWORD)(g) << 8) | ((DWORD)(b) << 16) | ((DWORD)(a) << 24))
static void quad(float x, float y, float w, float h, DWORD c) {
    if (g_ovN + 6 > OV_MAXV) return;
    float x0 = x / g_ovW * 2 - 1, x1 = (x + w) / g_ovW * 2 - 1, y0 = 1 - y / g_ovH * 2, y1 = 1 - (y + h) / g_ovH * 2;
    OvVert *v = g_ovV + g_ovN;
    v[0] = (OvVert){x0, y0, c}; v[1] = (OvVert){x1, y0, c}; v[2] = (OvVert){x0, y1, c};
    v[3] = (OvVert){x1, y0, c}; v[4] = (OvVert){x1, y1, c}; v[5] = (OvVert){x0, y1, c};
    g_ovN += 6;
}
static void frame_rect(float x, float y, float w, float h, float t, DWORD c) {
    quad(x, y, w, t, c); quad(x, y + h - t, w, t, c); quad(x, y, t, h, c); quad(x + w - t, y, t, h, c);
}
static float text_w(const char *s, float sc) { return (float)strlen(s) * 6 * sc - sc; }
static void text(float x, float y, float sc, DWORD c, const char *s) {
    for (; *s; s++, x += 6 * sc) {
        const BYTE *g = glyph(*s);
        for (int row = 0; row < 7; row++)
            for (int col = 0; col < 5;) {
                if (!(g[row] & (0x10 >> col))) { col++; continue; }
                int run = 0; while (col + run < 5 && (g[row] & (0x10 >> (col + run)))) run++;
                quad(x + col * sc, y + row * sc, run * sc, sc, c); col += run;
            }
    }
}
static void text_c(float cx, float y, float sc, DWORD c, const char *s) { text(cx - text_w(s, sc) / 2, y, sc, c, s); }

static void ov_release(void) {
    if (g_ovVS) ID3D11VertexShader_Release(g_ovVS); if (g_ovPS) ID3D11PixelShader_Release(g_ovPS);
    if (g_ovIL) ID3D11InputLayout_Release(g_ovIL); if (g_ovVB) ID3D11Buffer_Release(g_ovVB);
    if (g_ovBS) ID3D11BlendState_Release(g_ovBS); if (g_ovRS) ID3D11RasterizerState_Release(g_ovRS);
    if (g_ovDS) ID3D11DepthStencilState_Release(g_ovDS);
    g_ovVS = 0; g_ovPS = 0; g_ovIL = 0; g_ovVB = 0; g_ovBS = 0; g_ovRS = 0; g_ovDS = 0; g_ovDev = 0;
}
static int ov_init(ID3D11Device *dev) {
    static pD3DCompile compile;
    if (!compile) {
        HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
        if (!m) m = LoadLibraryA("d3dcompiler_43.dll");
        compile = m ? (pD3DCompile)(void *)GetProcAddress(m, "D3DCompile") : 0;
        if (!compile) { f17_log("overlay: no d3dcompiler"); return 0; }
    }
    static const char src[] =
        "struct V{float2 p:POSITION;float4 c:COLOR;};struct P{float4 p:SV_Position;float4 c:COLOR;};"
        "P vs(V v){P o;o.p=float4(v.p,0,1);o.c=v.c;return o;}"
        "float4 ps(P i):SV_Target{return i.c;}";
    ID3DBlob *vb = 0, *pb = 0, *err = 0;
    if (FAILED(compile(src, sizeof src - 1, "ov", 0, 0, "vs", "vs_4_0", 0, 0, &vb, &err)) ||
        FAILED(compile(src, sizeof src - 1, "ov", 0, 0, "ps", "ps_4_0", 0, 0, &pb, &err))) {
        f17_log("overlay: shader compile failed: %s", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
        return 0;
    }
    int ok = 1;
    ok &= SUCCEEDED(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), 0, &g_ovVS));
    ok &= SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), 0, &g_ovPS));
    D3D11_INPUT_ELEMENT_DESC el[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ok &= SUCCEEDED(ID3D11Device_CreateInputLayout(dev, el, 2, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), &g_ovIL));
    ID3D10Blob_Release(vb); ID3D10Blob_Release(pb);
    D3D11_BUFFER_DESC bd = {sizeof(OvVert) * OV_MAXV, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ok &= SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, 0, &g_ovVB));
    D3D11_BLEND_DESC bl; memset(&bl, 0, sizeof bl);
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD; bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ok &= SUCCEEDED(ID3D11Device_CreateBlendState(dev, &bl, &g_ovBS));
    D3D11_RASTERIZER_DESC rs; memset(&rs, 0, sizeof rs);
    rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_NONE; rs.DepthClipEnable = TRUE;
    ok &= SUCCEEDED(ID3D11Device_CreateRasterizerState(dev, &rs, &g_ovRS));
    D3D11_DEPTH_STENCIL_DESC ds; memset(&ds, 0, sizeof ds);
    ds.DepthEnable = FALSE; ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    ok &= SUCCEEDED(ID3D11Device_CreateDepthStencilState(dev, &ds, &g_ovDS));
    if (!ok) { f17_log("overlay: resource creation failed"); ov_release(); return 0; }
    g_ovDev = dev;
    f17_log("overlay: renderer ready");
    return 1;
}

static void ov_build(void) {
    float W = g_ovW, H = g_ovH;
    float u = (float)(int)(H / 270); if (u < 2) u = 2;
    float PW = 300 * u, PH = 150 * u, x0 = (float)(int)((W - PW) / 2), y0 = (float)(int)((H - PH) / 2);
    float colW = PW / 3;
    quad(0, 0, W, H, RGBA(0, 0, 0, 110));
    quad(x0, y0, PW, PH, RGBA(12, 18, 34, 245));
    frame_rect(x0, y0, PW, PH, u, RGBA(90, 120, 170, 255));
    text_c(x0 + PW / 2, y0 + 7 * u, 2 * u, RGBA(255, 255, 255, 255), "SIDE SELECT");
    // column headers and bands
    quad(x0 + u, y0 + 27 * u, colW - u, 106 * u, RGBA(30, 60, 140, 120));
    quad(x0 + 2 * colW, y0 + 27 * u, colW - u, 106 * u, RGBA(150, 30, 40, 120));
    int nh = 0, na = 0;
    for (int r = 0; r < OV_N; r++) if (ov_present(r)) { if (g_sides[r] == 0) nh++; else if (g_sides[r] == 1) na++; }
    char buf[32];
    sprintf(buf, "HOME (%d)", nh); text_c(x0 + colW / 2, y0 + 30 * u, u, RGBA(140, 190, 255, 255), buf);
    sprintf(buf, "AWAY (%d)", na); text_c(x0 + 2.5f * colW, y0 + 30 * u, u, RGBA(255, 150, 150, 255), buf);
    text_c(x0 + 1.5f * colW, y0 + 30 * u, u, RGBA(160, 160, 170, 255), "PLAYERS");
    // rows
    int order[OV_N] = {0, 1, 2, 3, 5, 6, 4, 7}, shown = 0;  // record 4 = KB or P7, then P8
    float ry = y0 + 42 * u, rh = (ov_record_count() > 7 ? 11 : 13) * u;
    for (int k = 0; k < OV_N; k++) {
        int r = order[k];
        if (!ov_present(r)) continue;
        BYTE *cm = g_cmObj; int *rec = cm ? (int *)(cm + 0x30 + r * 0x20) : 0;
        DWORD col = rec ? RGBA(rec[5] & 255, rec[6] & 255, rec[7] & 255, 255) : RGBA(200, 200, 200, 255);
        int s = g_sides[r];
        float cx = x0 + colW * (s == 0 ? 0.5f : s == 1 ? 2.5f : 1.5f), cw = 64 * u, y = ry + shown * rh;
        quad(cx - cw / 2, y, cw, 10 * u, col);
        frame_rect(cx - cw / 2, y, cw, 10 * u, u / 2 > 1 ? u / 2 : 1, RGBA(255, 255, 255, 200));
        text_c(cx, y + 1.5f * u, u, RGBA(10, 10, 10, 255), g_recName[r]);
        if (s != 0) text(cx - cw / 2 - 8 * u, y + 1.5f * u, u, RGBA(200, 200, 210, 200), "<");
        if (s != 1) text(cx + cw / 2 + 4 * u, y + 1.5f * u, u, RGBA(200, 200, 210, 200), ">");
        shown++;
    }
    text_c(x0 + PW / 2, y0 + PH - 12 * u, u, RGBA(220, 220, 225, 255), "LEFT/RIGHT: CHOOSE SIDE    A: CONTINUE    B: BACK");
}

static void ov_draw(IDXGISwapChain *sc) {
    ID3D11Device *dev = 0;
    if (FAILED(IDXGISwapChain_GetDevice(sc, &IID_ID3D11Device, (void **)&dev)) || !dev) return;
    if (dev != g_ovDev) { ov_release(); if (!ov_init(dev)) { g_ovBroken = 1; ID3D11Device_Release(dev); return; } }
    ID3D11Texture2D *bb = 0; ID3D11RenderTargetView *rtv = 0; ID3D11DeviceContext *ctx = 0;
    if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb)) || !bb) { ID3D11Device_Release(dev); return; }
    D3D11_TEXTURE2D_DESC td; ID3D11Texture2D_GetDesc(bb, &td);
    D3D11_RENDER_TARGET_VIEW_DESC rd; memset(&rd, 0, sizeof rd);
    rd.Format = td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM :
                td.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM :
                td.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM : td.Format;
    rd.ViewDimension = td.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
    HRESULT hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, &rd, &rtv);
    ID3D11Texture2D_Release(bb);
    if (FAILED(hr)) { static int once; if (!once++) f17_log("overlay: RTV failed %08lx fmt %d", hr, td.Format); ID3D11Device_Release(dev); return; }
    ID3D11Device_GetImmediateContext(dev, &ctx);
    g_ovW = (float)td.Width; g_ovH = (float)td.Height;

    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)g_ovVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        g_ovV = (OvVert *)ms.pData; g_ovN = 0;
        ov_build();
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)g_ovVB, 0);
        // save state
        ID3D11RenderTargetView *oRT[8] = {0}; ID3D11DepthStencilView *oDSV = 0;
        ID3D11BlendState *oBS = 0; FLOAT oBF[4]; UINT oSM; ID3D11DepthStencilState *oDSS = 0; UINT oSR;
        ID3D11RasterizerState *oRS = 0; D3D11_VIEWPORT oVP[16]; UINT nVP = 16;
        ID3D11InputLayout *oIL = 0; D3D11_PRIMITIVE_TOPOLOGY oTop; ID3D11Buffer *oVB = 0; UINT oStr, oOff;
        ID3D11VertexShader *oVS = 0; ID3D11PixelShader *oPS = 0; ID3D11GeometryShader *oGS = 0;
        ID3D11HullShader *oHS = 0; ID3D11DomainShader *oDS = 0;
        ID3D11DeviceContext_OMGetRenderTargets(ctx, 8, oRT, &oDSV);
        ID3D11DeviceContext_OMGetBlendState(ctx, &oBS, oBF, &oSM);
        ID3D11DeviceContext_OMGetDepthStencilState(ctx, &oDSS, &oSR);
        ID3D11DeviceContext_RSGetState(ctx, &oRS);
        ID3D11DeviceContext_RSGetViewports(ctx, &nVP, oVP);
        ID3D11DeviceContext_IAGetInputLayout(ctx, &oIL);
        ID3D11DeviceContext_IAGetPrimitiveTopology(ctx, &oTop);
        ID3D11DeviceContext_IAGetVertexBuffers(ctx, 0, 1, &oVB, &oStr, &oOff);
        ID3D11DeviceContext_VSGetShader(ctx, &oVS, 0, 0); ID3D11DeviceContext_PSGetShader(ctx, &oPS, 0, 0);
        ID3D11DeviceContext_GSGetShader(ctx, &oGS, 0, 0); ID3D11DeviceContext_HSGetShader(ctx, &oHS, 0, 0);
        ID3D11DeviceContext_DSGetShader(ctx, &oDS, 0, 0);
        // draw
        D3D11_VIEWPORT vp = {0, 0, g_ovW, g_ovH, 0, 1};
        UINT stride = sizeof(OvVert), off = 0; FLOAT bf[4] = {0};
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, 0);
        ID3D11DeviceContext_OMSetBlendState(ctx, g_ovBS, bf, 0xFFFFFFFF);
        ID3D11DeviceContext_OMSetDepthStencilState(ctx, g_ovDS, 0);
        ID3D11DeviceContext_RSSetState(ctx, g_ovRS);
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_IASetInputLayout(ctx, g_ovIL);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &g_ovVB, &stride, &off);
        ID3D11DeviceContext_VSSetShader(ctx, g_ovVS, 0, 0); ID3D11DeviceContext_PSSetShader(ctx, g_ovPS, 0, 0);
        ID3D11DeviceContext_GSSetShader(ctx, 0, 0, 0); ID3D11DeviceContext_HSSetShader(ctx, 0, 0, 0);
        ID3D11DeviceContext_DSSetShader(ctx, 0, 0, 0);
        ID3D11DeviceContext_Draw(ctx, g_ovN, 0);
        // restore
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 8, oRT, oDSV);
        ID3D11DeviceContext_OMSetBlendState(ctx, oBS, oBF, oSM);
        ID3D11DeviceContext_OMSetDepthStencilState(ctx, oDSS, oSR);
        ID3D11DeviceContext_RSSetState(ctx, oRS);
        ID3D11DeviceContext_RSSetViewports(ctx, nVP, oVP);
        ID3D11DeviceContext_IASetInputLayout(ctx, oIL);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, oTop);
        ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &oVB, &oStr, &oOff);
        ID3D11DeviceContext_VSSetShader(ctx, oVS, 0, 0); ID3D11DeviceContext_PSSetShader(ctx, oPS, 0, 0);
        ID3D11DeviceContext_GSSetShader(ctx, oGS, 0, 0); ID3D11DeviceContext_HSSetShader(ctx, oHS, 0, 0);
        ID3D11DeviceContext_DSSetShader(ctx, oDS, 0, 0);
        for (int i = 0; i < 8; i++) if (oRT[i]) ID3D11RenderTargetView_Release(oRT[i]);
        if (oDSV) ID3D11DepthStencilView_Release(oDSV); if (oBS) ID3D11BlendState_Release(oBS);
        if (oDSS) ID3D11DepthStencilState_Release(oDSS); if (oRS) ID3D11RasterizerState_Release(oRS);
        if (oIL) ID3D11InputLayout_Release(oIL); if (oVB) ID3D11Buffer_Release(oVB);
        if (oVS) ID3D11VertexShader_Release(oVS); if (oPS) ID3D11PixelShader_Release(oPS);
        if (oGS) ID3D11GeometryShader_Release(oGS); if (oHS) ID3D11HullShader_Release(oHS);
        if (oDS) ID3D11DomainShader_Release(oDS);
    }
    ID3D11RenderTargetView_Release(rtv);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
}

static int g_ovWasActive, g_ovHidden; static volatile LONG g_nPresent;

// The game opens its own dialogs (e.g. "adding players disables achievements ... Yes/No") on top of Side Select.
// They are drawn under our panel, so hide the panel while one is up: a new "PopupDP" starts popup mode, an A/B
// (or Enter/Esc) press that is released again ends it.
static int g_popup, g_popupStage; static ULONG_PTR g_ringSeen; static DWORD g_popupT;
static int ov_name_is(ULONG_PTR p, const char *n) {
    int l = (int)strlen(n) + 1;
    return p && !IsBadReadPtr((void *)p, l) && memcmp((void *)p, n, l) == 0;
}
static void ov_scan_ring(int act) {
    ULONG_PTR cnt = g_dpRing[0];
    if (cnt - g_ringSeen > 64) g_ringSeen = cnt - 64;
    for (; g_ringSeen < cnt; g_ringSeen++) {
        ULONG_PTR nm = g_dpRing[1 + (g_ringSeen & 63)];
        static LONG nlog;
        if (act && nm && !IsBadReadPtr((void *)nm, 4) && nlog < 60) { char b[40]; lstrcpynA(b, (char *)nm, 40); nlog++; f17_log("overlay: DP during Side Select: %s", b); }
        if (act && ov_name_is(nm, "PopupDP")) {
            if (!g_popup) f17_log("overlay: game dialog opened - panel hidden");
            g_popup = 1; g_popupStage = 0;
        }
    }
}
static void ov_popup_input(void) {
    int pressed = 0;
    for (int i = 0; i < 8; i++) { HJPadState p; if (hj_pad_get(i, &p) && (p.buttons & 0x3000)) pressed = 1; }
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid == GetCurrentProcessId() && ((GetAsyncKeyState(VK_RETURN) | GetAsyncKeyState(VK_ESCAPE)) & 0x8000)) pressed = 1;
    if (g_popupStage == 0 && pressed) g_popupStage = 1;
    else if (g_popupStage == 1 && !pressed) { g_popupStage = 2; g_popupT = GetTickCount(); }
    else if (g_popupStage == 2 && GetTickCount() - g_popupT > 300) {
        g_popup = 0; f17_log("overlay: game dialog answered - panel back");
        for (int r = 0; r < OV_N; r++) g_prevDir[r] = 1;
    }
}
static void ov_frame(IDXGISwapChain *sc) {
    InterlockedIncrement(&g_nPresent);
    BYTE *o = g_ssObj;
    int act = o != 0;   // never dereferenced: the DP object itself is short-lived
    if (act != g_ovWasActive) {
        f17_log("overlay: Side Select %s (obj %p)", act ? "opened" : "closed", o);
        if (act) {
            if (!g_sideEnforce) for (int r = 0; r < OV_N; r++) g_sides[r] = r == 0 ? 0 : -1;
            for (int r = 0; r < OV_N; r++) g_prevDir[r] = 1;   // ignore a direction already held on entry
            g_sideEnforce = 1;
        }
        g_ovWasActive = act;
        g_popup = 0; g_ovHidden = 0;
    }
    ov_scan_ring(act);
    if (!act || g_ovBroken) return;
    {   // View/Back button (or Tab) hides/shows the panel by hand, e.g. to answer a game dialog under it
        static int prevBack; int hidden = g_ovHidden;
        int back = 0;
        for (int i = 0; i < 8; i++) { HJPadState p; if (hj_pad_get(i, &p) && (p.buttons & 0x0020)) back = 1; }
        DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        if (pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_TAB) & 0x8000)) back = 1;
        if (back && !prevBack) { hidden = !hidden; f17_log("overlay: panel %s by hand", hidden ? "hidden" : "shown"); if (!hidden) for (int r = 0; r < OV_N; r++) g_prevDir[r] = 1; }
        prevBack = back; g_ovHidden = hidden;
        if (hidden) return;
    }
    if (g_popup) { ov_popup_input(); return; }
    ov_input();
    ov_draw(sc);
}

typedef HRESULT (STDMETHODCALLTYPE *PresentFn)(IDXGISwapChain *, UINT, UINT);
static PresentFn g_origPresent;
static HRESULT STDMETHODCALLTYPE hooked_present(IDXGISwapChain *sc, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) ov_frame(sc);
    return g_origPresent(sc, sync, flags);
}

static DWORD WINAPI overlay_install_thread(LPVOID unused) {
    (void)unused;
    HMODULE d3d = LoadLibraryA("d3d11.dll");
    PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN create = d3d ? (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)(void *)GetProcAddress(d3d, "D3D11CreateDeviceAndSwapChain") : 0;
    if (!create) { f17_log("overlay: no d3d11"); return 0; }
    WNDCLASSA wc; memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcA; wc.hInstance = g_self; wc.lpszClassName = "F17_8_ovdummy";
    RegisterClassA(&wc);
    HWND w = CreateWindowA("F17_8_ovdummy", "", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, 0, 0, g_self, 0);
    DXGI_SWAP_CHAIN_DESC sd; memset(&sd, 0, sizeof sd);
    sd.BufferCount = 1; sd.BufferDesc.Width = 64; sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = w; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain *sc = 0; ID3D11Device *dev = 0; ID3D11DeviceContext *ctx = 0;
    HRESULT hr = create(0, D3D_DRIVER_TYPE_HARDWARE, 0, 0, 0, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, 0, &ctx);
    if (FAILED(hr)) hr = create(0, D3D_DRIVER_TYPE_WARP, 0, 0, 0, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, 0, &ctx);
    if (FAILED(hr)) { f17_log("overlay: dummy device failed %08lx", hr); DestroyWindow(w); return 0; }
    void **vt = *(void ***)sc;
    g_origPresent = (PresentFn)vt[8];
    void *fn = (void *)hooked_present;
    int ok = write_mem(&vt[8], &fn, 8);
    IDXGISwapChain_Release(sc); ID3D11DeviceContext_Release(ctx); ID3D11Device_Release(dev);
    DestroyWindow(w);
    f17_log("overlay: Present hook %s", ok ? "ok" : "FAILED");
    if (ok) {
        CloseHandle(CreateThread(0, 0, side_writer_thread, 0, 0, 0));
        Sleep(15000);
        f17_log("overlay: %ld Present calls in first 15 s after hook; slot guard hits %ld", g_nPresent, g_badIdx);
        if (GetPrivateProfileIntA("F17_8", "OvDebug", 0, g_ini))
            for (BYTE *last = (BYTE *)1;; Sleep(500)) {
                BYTE *o = g_ssObj;
                static ULONG_PTR rd; ULONG_PTR wr = g_dpRing[0];
                for (; rd < wr; rd++) { BYTE *nm = (BYTE *)g_dpRing[1 + (rd & 63)]; f17_log("ovdbg: DP %s", nm && readable(nm) ? (char *)nm : "?"); }
                if (o != last) { f17_log("ovdbg: ssObj=%p", o); last = o; }
            }
    }
    return 0;
}

static void overlay_start(void) {
    if (!GetPrivateProfileIntA("F17_8", "SidePanel", 1, g_ini)) { f17_log("overlay: disabled (SidePanel=0)"); return; }
    CloseHandle(CreateThread(0, 0, ssdp_hook_thread, 0, 0, 0));
    CloseHandle(CreateThread(0, 0, overlay_install_thread, 0, 0, 0));
}
