/* plat_win.c - Windows platform layer: a resizable window with an OpenGL
 * 1.x context (Alt+Enter: borderless full screen), keyboard, XInput pads,
 * waveOut audio, the clock and the data folder.
 *
 * The Windows build is the test bed for the PS Vita port: the game runs on
 * the same portable runtime (no real Win32/DirectX calls from game code), so
 * whatever works here works on the Vita, which only swaps this file.
 */
#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>
#include "rally.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "opengl32.lib")

static LARGE_INTEGER s_freq, s_t0;
static char s_data_dir[MAX_PATH];
static HWND s_wnd;
static HDC s_dc;
static int s_quit;

/* ---- time ------------------------------------------------------------------ */
uint64_t plat_time_us(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((t.QuadPart - s_t0.QuadPart) * 1000000ull / (uint64_t)s_freq.QuadPart);
}

void plat_mem_info(unsigned *heap_kb, unsigned *vram_free_kb, unsigned *ram_free_kb)
{
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    *heap_kb = (unsigned)(pmc.PagefileUsage / 1024);   /* private bytes */
    *vram_free_kb = *ram_free_kb = 0;
}

void plat_sleep_us(uint32_t us)
{
    /* with timeBeginPeriod(1) Sleep is good to about a millisecond */
    if (us >= 1000) Sleep(us / 1000);
    else Sleep(0);
}

struct job { void (*fn)(void *); void *arg; };
static DWORD WINAPI job_thread(LPVOID p)
{
    struct job j = *(struct job *)p;
    free(p);
    j.fn(j.arg);
    return 0;
}

void *plat_sem_new(int initial) { return CreateSemaphoreA(NULL, initial, 0x7FFFFFFF, NULL); }
void plat_sem_wait(void *sem) { WaitForSingleObject((HANDLE)sem, INFINITE); }
void plat_sem_post(void *sem) { ReleaseSemaphore((HANDLE)sem, 1, NULL); }

void plat_thread_start(void (*fn)(void *), void *arg)
{
    struct job *j = (struct job *)malloc(sizeof *j);
    HANDLE h;
    if (!j) { fn(arg); return; }
    j->fn = fn; j->arg = arg;
    h = CreateThread(NULL, 0, job_thread, j, 0, NULL);
    if (h) { SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(h); }
    else { free(j); fn(arg); }
}

/* ---- data folder --------------------------------------------------------------- */
const char *plat_data_dir(void) { return s_data_dir; }

static int file_exists(const char *p)
{
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* RALLY_DATA, else the exe's folder, else data\segarallychpc\ beside it (the
 * converter's output folder), else ..\_Game (build\ next to _Game\) */
static void find_data_dir(void)
{
    char exe[MAX_PATH], *slash, probe[MAX_PATH];
    const char *env = getenv("RALLY_DATA");
    int up, k;
    if (env && *env) {
        snprintf(s_data_dir, sizeof s_data_dir, "%s%s", env,
                 (env[strlen(env) - 1] == '\\' || env[strlen(env) - 1] == '/') ? "" : "\\");
        return;
    }
    GetModuleFileNameA(NULL, exe, sizeof exe);
    slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(probe, sizeof probe, "%sRALLYD3D.EXE", exe);
    if (file_exists(probe)) { strcpy(s_data_dir, exe); return; }
    snprintf(probe, sizeof probe, "%sdata\\segarallychpc\\RALLYD3D.EXE", exe);
    if (file_exists(probe)) { snprintf(s_data_dir, sizeof s_data_dir, "%sdata\\segarallychpc\\", exe); return; }
    for (up = 1; up <= 3; up++) {
        char base[MAX_PATH];
        strcpy(base, exe);
        for (k = 0; k < up; k++) {
            size_t n = strlen(base);
            if (n && base[n - 1] == '\\') base[n - 1] = 0;
            slash = strrchr(base, '\\');
            if (slash) slash[1] = 0;
        }
        snprintf(probe, sizeof probe, "%s_Game\\RALLYD3D.EXE", base);
        if (file_exists(probe)) { snprintf(s_data_dir, sizeof s_data_dir, "%s_Game\\", base); return; }
    }
    strcpy(s_data_dir, exe);
}

void plat_message(const char *title, const char *text)
{
    MessageBoxA(s_wnd, text, title, MB_OK | MB_ICONINFORMATION);
}

/* ---- keyboard --------------------------------------------------------------------- */
#define KQ 64
static struct { int vk, down; } s_keyq[KQ];
static int s_kq_head, s_kq_n;

static void key_push(int vk, int down)
{
    if (s_kq_n == KQ) return;
    s_keyq[(s_kq_head + s_kq_n++) % KQ].vk = vk;
    s_keyq[(s_kq_head + s_kq_n - 1) % KQ].down = down;
}

int plat_key_event(int *vk, int *down)
{
    if (!s_kq_n) return 0;
    *vk = s_keyq[s_kq_head].vk;
    *down = s_keyq[s_kq_head].down;
    s_kq_head = (s_kq_head + 1) % KQ;
    s_kq_n--;
    return 1;
}

/* RALLY_KEYS="t0-t1:vk;...": scripted key presses for tests (seconds since
 * start, Windows virtual-key codes in decimal, e.g. 13 Enter, 38 Up) */
#define MAX_SCRIPT_KEYS 64
static struct { double t0, t1; int vk, down; } s_skeys[MAX_SCRIPT_KEYS];
static int s_nskeys = -1;

static void script_keys(void)
{
    double t = plat_time_us() / 1e6;
    int i;
    if (s_nskeys < 0) {
        const char *k = getenv("RALLY_KEYS");
        s_nskeys = 0;
        while (k && *k && s_nskeys < MAX_SCRIPT_KEYS) {
            double a, b;
            int vk;
            if (sscanf(k, "%lf-%lf:%d", &a, &b, &vk) == 3) {
                s_skeys[s_nskeys].t0 = a; s_skeys[s_nskeys].t1 = b; s_skeys[s_nskeys].vk = vk;
                s_nskeys++;
            }
            while (*k && *k != ';') k++;
            if (*k) k++;
        }
    }
    for (i = 0; i < s_nskeys; i++) {
        int on = t >= s_skeys[i].t0 && t < s_skeys[i].t1;
        if (on != s_skeys[i].down) { s_skeys[i].down = on; key_push(s_skeys[i].vk, on); }
    }
}

static int script_key_down(int vk)
{
    int i;
    for (i = 0; i < (s_nskeys > 0 ? s_nskeys : 0); i++)
        if (s_skeys[i].vk == vk && s_skeys[i].down) return 1;
    return 0;
}

static int pad_key_down(int vk);
static int s_enter_latched;           /* Alt+Enter took this Enter: not the game's until it is let go */

int plat_has_focus(void) { return (s_wnd && GetForegroundWindow() == s_wnd) || s_nskeys > 0; }
int plat_key_down(int vk)
{
    if (script_key_down(vk)) return 1;
    if (!s_wnd || GetForegroundWindow() != s_wnd) return 0;
    if (vk == VK_RETURN) {            /* Alt+Enter: full screen, not Start (Alt may be let go first) */
        if (s_enter_latched && !(GetAsyncKeyState(VK_RETURN) & 0x8000)) s_enter_latched = 0;
        if (s_enter_latched || (GetAsyncKeyState(VK_MENU) & 0x8000)) return pad_key_down(vk);
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0 || pad_key_down(vk);
}

/* ---- window -------------------------------------------------------------------------- */
/* window modes: 0..3 = 1x..4x of 480 lines (4:3 or 16:9), 4 = borderless
 * full screen over the monitor; s_win_last: the windowed mode Alt+Enter
 * returns to */
static int s_win_mode = 1, s_win_wide, s_win_last = 1;

int plat_has_window_modes(void) { return 1; }
int plat_window_mode(void) { return s_win_mode; }

void plat_window_set(int mode, int wide)
{
    MONITORINFO mi;
    if (mode < 0 || mode >= PLAT_WIN_MODES) mode = 1;
    mi.cbSize = sizeof mi;
    GetMonitorInfoA(MonitorFromWindow(s_wnd, MONITOR_DEFAULTTONEAREST), &mi);
    s_win_wide = wide;
    if (mode == 4) {
        RECT m = mi.rcMonitor;
        SetWindowLongA(s_wnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(s_wnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        int h = 480 * (mode + 1), w = wide ? ((h * 16 / 9) + 1) & ~1 : h * 4 / 3;
        RECT wa = mi.rcWork, r;
        int maxw, maxh;
        DWORD st = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        r.left = r.top = 0; r.right = 640; r.bottom = 480;
        AdjustWindowRect(&r, st, FALSE);
        maxw = (wa.right - wa.left) - ((r.right - r.left) - 640);
        maxh = (wa.bottom - wa.top) - ((r.bottom - r.top) - 480);
        if (w > maxw) { h = h * maxw / w; w = maxw; }   /* bigger than the screen: the largest that fits */
        if (h > maxh) { w = w * maxh / h; h = maxh; }
        r.left = r.top = 0; r.right = w; r.bottom = h;
        AdjustWindowRect(&r, st, FALSE);
        SetWindowLongA(s_wnd, GWL_STYLE, st);
        SetWindowPos(s_wnd, HWND_NOTOPMOST,
                     wa.left + ((wa.right - wa.left) - (r.right - r.left)) / 2,
                     wa.top + ((wa.bottom - wa.top) - (r.bottom - r.top)) / 2,
                     r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        s_win_last = mode;
    }
    s_win_mode = mode;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CLOSE: s_quit = 1; return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) {   /* Alt+Enter: full screen <-> the last window size */
            if (!(lp & (1 << 30))) plat_window_set(s_win_mode == 4 ? s_win_last : 4, s_win_wide);
            s_enter_latched = 1;
            return 0;
        }
        if (wp == VK_F4) { s_quit = 1; return 0; }
        key_push((int)wp, 1);
        return 0;   /* Alt alone would open the system menu and stall the game */
    case WM_SYSKEYUP:
        if (wp == VK_RETURN && s_enter_latched) { s_enter_latched = 0; return 0; }
        key_push((int)wp, 0);
        return 0;
    case WM_SYSCHAR: return 0;
    case WM_KEYDOWN:
        if (wp == VK_RETURN && s_enter_latched) return 0;   /* the Alt+Enter's, Alt let go first */
        key_push((int)wp, 1);
        return 0;
    case WM_KEYUP:
        if (wp == VK_RETURN && s_enter_latched) { s_enter_latched = 0; return 0; }
        key_push((int)wp, 0);
        return 0;
    case WM_SYSCOMMAND: if ((wp & 0xFFF0) == SC_KEYMENU) return 0; break;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && s_win_mode == 4) { SetCursor(NULL); return TRUE; }
        break;
    }
    return DefWindowProcA(h, m, wp, lp);
}

int plat_init(void)
{
    WNDCLASSA wc;
    PIXELFORMATDESCRIPTOR pfd;
    RECT r, wa;
    HGLRC rc;
    int pf, scale = 2;
    {
        typedef BOOL (WINAPI *DpiFn)(void);
        DpiFn f = (DpiFn)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDPIAware");
        if (f) f();
    }
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "SegaRallyRecomp";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
    while (scale > 1 && (640 * scale > wa.right - wa.left - 32 || 480 * scale > wa.bottom - wa.top - 64)) scale--;
    r.left = 0; r.top = 0; r.right = 640 * scale; r.bottom = 480 * scale;
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    s_wnd = CreateWindowA("SegaRallyRecomp", "Sega Rally Championship", WS_OVERLAPPEDWINDOW,
                          wa.left + ((wa.right - wa.left) - (r.right - r.left)) / 2,
                          wa.top + ((wa.bottom - wa.top) - (r.bottom - r.top)) / 2,
                          r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!s_wnd) return 0;
    s_dc = GetDC(s_wnd);
    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pf = ChoosePixelFormat(s_dc, &pfd);
    SetPixelFormat(s_dc, pf, &pfd);
    rc = wglCreateContext(s_dc);
    if (!rc || !wglMakeCurrent(s_dc, rc)) return 0;
    plat_set_vsync(0);   /* the frame pacer keeps the time */
    rt_log("plat: OpenGL %s (%s)\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    return 1;
}

void plat_show(void)
{
    if (s_wnd && !IsWindowVisible(s_wnd)) {
        ShowWindow(s_wnd, SW_SHOW);
        SetForegroundWindow(s_wnd);
    }
}

void plat_set_vsync(int on)
{
    typedef BOOL (WINAPI *SwapFn)(int);
    SwapFn swap = (SwapFn)wglGetProcAddress("wglSwapIntervalEXT");
    if (swap) swap(on);
}

void plat_screen_size(int *w, int *h)
{
    RECT r;
    if (s_wnd && GetClientRect(s_wnd, &r) && r.right > 0 && r.bottom > 0) { *w = r.right; *h = r.bottom; }
    else { *w = 640; *h = 480; }
}

/* RALLY_SHOT=N: save every Nth frame as shot_XXXX.bmp in the working folder */
static void debug_shot(void)
{
    static int frame, every = -1, from;
    if (every < 0) {
        every = getenv("RALLY_SHOT") ? atoi(getenv("RALLY_SHOT")) : 0;
        from = getenv("RALLY_SHOT_FROM") ? atoi(getenv("RALLY_SHOT_FROM")) : 0;   /* first frame */
    }
    frame++;
    if (every > 0 && frame >= from && frame % every == 0) {
        static unsigned char *px;
        static int pxsize;
        int w, h, size;
        char name[64];
        FILE *f;
        BITMAPFILEHEADER fh;
        BITMAPINFOHEADER ih;
        plat_screen_size(&w, &h);
        w &= ~3;
        size = w * h * 3;
        if (size > pxsize) { free(px); px = (unsigned char *)malloc(size); pxsize = px ? size : 0; }
        if (!px) return;
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadBuffer(GL_BACK);
        glReadPixels(0, 0, w, h, 0x80E0 /* GL_BGR */, GL_UNSIGNED_BYTE, px);
        snprintf(name, sizeof name, "shot_%04d.bmp", frame / every);
        f = fopen(name, "wb");
        if (!f) return;
        memset(&fh, 0, sizeof fh); memset(&ih, 0, sizeof ih);
        fh.bfType = 0x4d42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + size;
        ih.biSize = sizeof ih; ih.biWidth = w; ih.biHeight = h; ih.biPlanes = 1; ih.biBitCount = 24;
        fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f); fwrite(px, size, 1, f);
        fclose(f);
    }
}

void plat_swap(void) { debug_shot(); SwapBuffers(s_dc); }

static void xinput_poll(void);
static void pad_keys(void);

int plat_pump(void)
{
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    script_keys();
    xinput_poll();
    pad_keys();
    return !s_quit;
}

/* ---- XInput pads ------------------------------------------------------------------------ */
/* The Xbox 360 port's layout (xbox360/plat_x360.cpp), so the pad drives the
 * same on both:
 *   left stick / d-pad  steer            A or RT   accelerate
 *   X or LT             brake            B         back
 *   Y                   change view      LB / RB   shift down / up
 *   START               Enter            BACK      the port's options menu
 * and, for the records screens, Y = Page Up, X = Page Down. Driving goes
 * through the game's pad table (port.c console_pad_table: key010..key019 of
 * RALLY.INI); the keys are for the screens that read only keys (the attract
 * demo and the title take START as Enter). Joystick 1's controller sends the
 * keys.
 *
 * Read once a pump into s_xpad; an empty slot is looked at again only every
 * second or so (XInputGetState on an empty slot is slow). Joystick 1 is the
 * first controller pressed, in any slot (as player 1 on the Xbox 360),
 * joystick 2 the next one connected. */
#define XB_DPAD_UP 0x0001
#define XB_DPAD_DOWN 0x0002
#define XB_DPAD_LEFT 0x0004
#define XB_DPAD_RIGHT 0x0008
#define XB_START 0x0010
#define XB_BACK 0x0020
#define XB_LB 0x0100
#define XB_RB 0x0200
#define XB_A 0x1000
#define XB_B 0x2000
#define XB_X 0x4000
#define XB_Y 0x8000
#define XB_TRIGGER 40                 /* a trigger past this is pressed (as on the 360) */

typedef struct { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XPad;
typedef struct { DWORD packet; XPad pad; } XState;
typedef DWORD (WINAPI *XGetStateFn)(DWORD, XState *);
static XGetStateFn s_xget;
static int s_xinit, s_xon[4], s_first = -1;   /* s_first: joystick 1's slot */
static XState s_xpad[4];
static uint64_t s_xprobe[4], s_first_gone;

static void xinput_poll(void)
{
    uint64_t now = plat_time_us();
    int i;
    if (!s_xinit) {
        static const char *const dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
        s_xinit = 1;
        for (i = 0; i < 3 && !s_xget; i++) {
            HMODULE m = LoadLibraryA(dlls[i]);
            if (m) s_xget = (XGetStateFn)GetProcAddress(m, "XInputGetState");
        }
        if (!s_xget) rt_log("plat: no XInput: controllers not read\n");
    }
    if (!s_xget) return;
    for (i = 0; i < 4; i++) {
        int on;
        if (!s_xon[i] && now < s_xprobe[i]) continue;
        on = s_xget((DWORD)i, &s_xpad[i]) == ERROR_SUCCESS;
        if (!on) {
            memset(&s_xpad[i], 0, sizeof s_xpad[i]);
            s_xprobe[i] = now + 1000000u + 250000u * (unsigned)i;
        }
        if (on != s_xon[i]) rt_log("plat: controller %d %s\n", i + 1, on ? "connected" : "disconnected");
        s_xon[i] = on;
    }
    /* joystick 1's controller gone: its place is kept 5 s (a wireless
     * drop-out), so that player 2's does not take it over in 1P vs 2P */
    if (s_first >= 0 && !s_xon[s_first]) {
        if (!s_first_gone) s_first_gone = now | 1;
        else if (now - s_first_gone > 5000000u) { s_first = -1; s_first_gone = 0; }
    } else s_first_gone = 0;
    if (s_first < 0 && s_wnd && GetForegroundWindow() == s_wnd)
        for (i = 0; i < 4; i++)
            if (s_xpad[i].pad.buttons || s_xpad[i].pad.lt > XB_TRIGGER || s_xpad[i].pad.rt > XB_TRIGGER) {
                s_first = i;
                rt_log("plat: controller %d is joystick 1\n", i + 1);
                break;
            }
}

/* the controller read as joystick index (0 / 1); 0: none */
static int xpad_get(int index, XState *st)
{
    int i, slot = s_first;
    if (!s_xinit) xinput_poll();
    for (i = 0; i < 4 && slot < 0; i++) if (s_xon[i]) slot = i;
    if (index == 1) {
        int first = slot;
        slot = -1;
        for (i = 0; i < 4 && slot < 0; i++) if (s_xon[i] && i != first) slot = i;
    }
    if (index < 0 || index > 1 || slot < 0 || !s_xon[slot]) {
        memset(st, 0, sizeof *st);
        return 0;
    }
    *st = s_xpad[slot];
    return 1;
}

int plat_pad_pressed(void) { return s_first >= 0; }

/* the keys a button stands for (Windows virtual-key codes); a button that
 * also sent a driving key would do two things at once */
static const struct { WORD button; int vk; } s_padkeys[] = {
    { XB_DPAD_UP, 0x26 }, { XB_DPAD_DOWN, 0x28 }, { XB_DPAD_LEFT, 0x25 }, { XB_DPAD_RIGHT, 0x27 },
    { XB_START, 0x0D },                                   /* Enter */
    { XB_X, 0x22 }, { XB_Y, 0x21 },                       /* Page Down / Up: the records */
};
#define NPADKEYS (int)(sizeof s_padkeys / sizeof s_padkeys[0])
/* the keys of the game's secret codes, where the port turns them on */
static const struct { WORD button; int vk; } s_codekeys[] = { { XB_X, 'X' }, { XB_Y, 'Y' }, { XB_RB, 'Z' }, { XB_X, 'A' } };
#define NCODEKEYS (int)(sizeof s_codekeys / sizeof s_codekeys[0])
static WORD s_pad_keys_held;
static int s_code_keys_held;             /* a bit for each of s_codekeys */
static int s_pad_keys_on = 1, s_code_keys_on;
static int s_space_pad = -1, s_space_held;

void plat_pad_keys(int on)
{
    if (on && !s_pad_keys_on) {       /* buttons held as the keys come back send no key down */
        XState st;
        xpad_get(0, &st);
        s_pad_keys_held = st.pad.buttons;
    }
    s_pad_keys_on = on;
}
void plat_pad_space(int index) { s_space_pad = index; }
void plat_pad_code_keys(int on) { s_code_keys_on = on; }

int plat_pad_code_only(int vk)
{
    int i;
    if (!s_code_keys_on) return 0;
    for (i = 0; i < NCODEKEYS; i++)
        if (s_codekeys[i].vk == vk) return !(GetAsyncKeyState(vk) & 0x8000);
    return 0;
}

static void pad_keys(void)
{
    XState st;
    WORD b, changed, held;
    int i;
    xpad_get(0, &st);
    held = (s_pad_keys_on && s_wnd && GetForegroundWindow() == s_wnd) ? st.pad.buttons : 0;
    b = held;
    /* RB + X is the keys X + Z of a code (the records' ghost replay): X does
     * not turn the page then */
    if (s_code_keys_on && (b & XB_RB)) b &= ~XB_X;
    changed = b ^ s_pad_keys_held;
    for (i = 0; i < NPADKEYS; i++)
        if (changed & s_padkeys[i].button) key_push(s_padkeys[i].vk, (b & s_padkeys[i].button) != 0);
    s_pad_keys_held = b;
    b = held;
    for (i = 0; i < NCODEKEYS; i++) {
        int down = (b & s_codekeys[i].button) && s_code_keys_on >= (s_codekeys[i].vk == 'A' ? 2 : 1);
        if (down != (s_code_keys_held >> i & 1)) {
            key_push(s_codekeys[i].vk, down);
            s_code_keys_held ^= 1 << i;
        }
    }
    {   /* player 2's START: Space */
        int down = 0;
        if (s_space_pad >= 0 && s_wnd && GetForegroundWindow() == s_wnd) {
            xpad_get(s_space_pad, &st);
            down = (st.pad.buttons & XB_START) != 0;
        }
        if (down != s_space_held) key_push(0x20, down);
        s_space_held = down;
    }
}

static int pad_key_down(int vk)
{
    int i;
    for (i = 0; i < NPADKEYS; i++)
        if (s_padkeys[i].vk == vk && (s_pad_keys_held & s_padkeys[i].button)) return 1;
    for (i = 0; i < NCODEKEYS; i++)
        if (s_codekeys[i].vk == vk && (s_code_keys_held >> i & 1)) return 1;
    return vk == 0x20 && s_space_held;
}

static int stick(int v)
{
    v >>= 8;                                      /* -128..127 */
    return v > 24 ? (v - 24) * 127 / 103 : v < -24 ? (v + 24) * 128 / 104 : 0;   /* dead zone */
}

/* buttons 1..8 = A B X Y LB RB Back Start (RT also A, LT also X), the d-pad
 * as the POV hat and steering, X = steering, Y = the left stick's up / down,
 * Z = the triggers as one axis (RT up = accelerate, LT down = brake: the
 * analog pad, DeviceSelect 4, takes it as Y, port.c analog_pad) */
void plat_joy(int index, PlatJoy *j)
{
    static const WORD map[8] = { XB_A, XB_B, XB_X, XB_Y, XB_LB, XB_RB, XB_BACK, XB_START };
    XState st;
    WORD b;
    int i, lx, ly;
    memset(j, 0, sizeof *j);
    j->pov = -1;
    if (index < 0 || index > 1) return;
    /* always there, centred without a controller: the game looks for its
     * joysticks only once, at start (0x45B370), and would never read one
     * connected later */
    j->present = 1;
    if (!xpad_get(index, &st)) return;
    b = st.pad.buttons;
    lx = stick(st.pad.lx);
    ly = -stick(st.pad.ly);
    for (i = 0; i < 8; i++) if (b & map[i]) j->buttons |= 1u << i;
    if (st.pad.rt > XB_TRIGGER) j->buttons |= 1u << 0;
    if (st.pad.lt > XB_TRIGGER) j->buttons |= 1u << 2;
    if (b & XB_DPAD_LEFT) lx = -128;
    if (b & XB_DPAD_RIGHT) lx = 127;
    j->x = lx * 256;
    j->y = ly * 256;
    j->z = ((int)st.pad.lt - (int)st.pad.rt) * 128;
    {
        int up = b & XB_DPAD_UP, dn = b & XB_DPAD_DOWN, lf = b & XB_DPAD_LEFT, rt = b & XB_DPAD_RIGHT;
        if (up) j->pov = rt ? 4500 : lf ? 31500 : 0;
        else if (dn) j->pov = rt ? 13500 : lf ? 22500 : 18000;
        else if (rt) j->pov = 9000;
        else if (lf) j->pov = 27000;
    }
}

/* ---- audio: waveOut with a feeder thread -------------------------------------------------- */
static PlatAudioCb s_cb;
static CRITICAL_SECTION s_cs;
#define NBUF 4
#define BUFFRAMES 1024

static DWORD WINAPI audio_thread(LPVOID p)
{
    HWAVEOUT wo;
    WAVEFORMATEX f;
    WAVEHDR hdr[NBUF];
    static int16_t buf[NBUF][BUFFRAMES * 2];
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    int i;
    (void)p;
    memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = 44100; f.wBitsPerSample = 16;
    f.nBlockAlign = 4; f.nAvgBytesPerSec = 44100 * 4;
    if (waveOutOpen(&wo, WAVE_MAPPER, &f, (DWORD_PTR)ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        rt_log("plat: no audio output\n");
        return 0;
    }
    memset(hdr, 0, sizeof hdr);
    for (i = 0; i < NBUF; i++) {
        hdr[i].lpData = (LPSTR)buf[i];
        hdr[i].dwBufferLength = BUFFRAMES * 4;
        waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
        memset(buf[i], 0, sizeof buf[i]);
        waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
    }
    for (;;) {
        WaitForSingleObject(ev, 50);
        for (i = 0; i < NBUF; i++) {
            if (hdr[i].dwFlags & WHDR_DONE) {
                EnterCriticalSection(&s_cs);
                s_cb(buf[i], BUFFRAMES);
                LeaveCriticalSection(&s_cs);
                waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
            }
        }
    }
}

void plat_audio_start(PlatAudioCb cb)
{
    HANDLE h;
    s_cb = cb;
    h = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    if (h) { SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(h); }
}

void plat_audio_lock(void) { if (s_cb) EnterCriticalSection(&s_cs); }
void plat_audio_unlock(void) { if (s_cb) LeaveCriticalSection(&s_cs); }

/* ---- crash report: exception, lifted state, symbolised host stack (rally.pdb) ---------------- */
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
    HANDLE proc = GetCurrentProcess(), th = GetCurrentThread();
    STACKFRAME64 sf;
    CONTEXT ctx = *ep->ContextRecord;
    char symbuf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)symbuf;
    int i;
    rt_log("\n*** CRASH: exception 0x%08lx at %p", ep->ExceptionRecord->ExceptionCode,
           ep->ExceptionRecord->ExceptionAddress);
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
        rt_log(" (%s 0x%08lx)", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
               (unsigned long)ep->ExceptionRecord->ExceptionInformation[1]);
    rt_log("\n  guest: in 0x%08X eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
           g_cur_func, g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
    { void dump_icalls(void); void rally_debug_dump(void); dump_icalls(); rally_debug_dump(); }
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(proc, NULL, TRUE);
    memset(&sf, 0, sizeof sf);
    sf.AddrPC.Offset = ctx.Eip; sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Ebp; sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Esp; sf.AddrStack.Mode = AddrModeFlat;
    for (i = 0; i < 40 && StackWalk64(IMAGE_FILE_MACHINE_I386, proc, th, &sf, &ctx, NULL,
                                       SymFunctionTableAccess64, SymGetModuleBase64, NULL); i++) {
        DWORD64 disp = 0;
        memset(sym, 0, sizeof symbuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        if (SymFromAddr(proc, sf.AddrPC.Offset, &disp, sym)) {
            IMAGEHLP_LINE64 line;
            DWORD ld = 0;
            line.SizeOfStruct = sizeof line;
            if (SymGetLineFromAddr64(proc, sf.AddrPC.Offset, &ld, &line))
                rt_log("  #%d %s+0x%llx (%s:%lu)\n", i, sym->Name, disp, line.FileName, line.LineNumber);
            else
                rt_log("  #%d %s+0x%llx\n", i, sym->Name, disp);
        } else {
            if (i > 2) break;
            rt_log("  #%d 0x%08llx\n", i, sf.AddrPC.Offset);
        }
    }
    if (!GetConsoleWindow())   /* a window program: the window would just vanish */
        MessageBoxA(NULL, "The game stopped with an error.\n\nThe details are in rally_log.txt, in the game folder.",
                    "Sega Rally Championship", MB_OK | MB_ICONERROR);
    ExitProcess(3);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* ---- RALLY_SAMPLE=ms: sampling profiler ---------------------------------------------------- *
 * Every few ms the game thread is suspended and the lifted function running
 * (g_cur_func) and the host function (EIP, symbolised) are counted; every
 * 5 s the most frequent ones go to the log, with the share of samples spent
 * sleeping or waiting in the OS. */
static HANDLE s_mainthread;
#define PROF_N 4096
static struct { uint32_t key; unsigned n; } s_prof_g[PROF_N], s_prof_h[PROF_N];

static void prof_add(void *tab, uint32_t key)
{
    struct { uint32_t key; unsigned n; } *t = tab;
    uint32_t i = (key * 2654435761u) & (PROF_N - 1);
    while (t[i].n && t[i].key != key) i = (i + 1) & (PROF_N - 1);
    t[i].key = key;
    t[i].n++;
}

static int prof_cmp(const void *a, const void *b)
{
    return (int)((const unsigned *)b)[1] - (int)((const unsigned *)a)[1];
}

static void prof_dump(unsigned total)
{
    HANDLE proc = GetCurrentProcess();
    char symbuf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)symbuf;
    int i;
    qsort(s_prof_g, PROF_N, sizeof s_prof_g[0], prof_cmp);
    qsort(s_prof_h, PROF_N, sizeof s_prof_h[0], prof_cmp);
    rt_log("[profile] %u samples; lifted functions:", total);
    for (i = 0; i < 12 && s_prof_g[i].n; i++)
        rt_log(" %08X %u%%", s_prof_g[i].key, s_prof_g[i].n * 100 / (total ? total : 1));
    rt_log("\n[profile] host:");
    for (i = 0; i < 12 && s_prof_h[i].n; i++) {
        DWORD64 disp = 0;
        memset(sym, 0, sizeof symbuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        if (SymFromAddr(proc, s_prof_h[i].key, &disp, sym)) rt_log(" %s %u%%", sym->Name, s_prof_h[i].n * 100 / (total ? total : 1));
        else rt_log(" %08X %u%%", s_prof_h[i].key, s_prof_h[i].n * 100 / (total ? total : 1));
    }
    rt_log("\n");
    memset(s_prof_g, 0, sizeof s_prof_g);
    memset(s_prof_h, 0, sizeof s_prof_h);
}

static DWORD WINAPI prof_thread(LPVOID p)
{
    int period = (int)(INT_PTR)p;
    unsigned total = 0;
    uint64_t next = plat_time_us() + 5000000;
    SymSetOptions(SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    for (;;) {
        CONTEXT c;
        Sleep(period);
        if (SuspendThread(s_mainthread) == (DWORD)-1) return 0;
        memset(&c, 0, sizeof c);
        c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(s_mainthread, &c)) {
            DWORD64 base = SymGetModuleBase64(GetCurrentProcess(), c.Eip);
            /* outside the exe (OS / driver code): count the caller frame instead */
            prof_add(s_prof_h, base == 0x60000000u ? (uint32_t)c.Eip : 0xFFFFFFFFu);
            prof_add(s_prof_g, g_cur_func);
            total++;
        }
        ResumeThread(s_mainthread);
        if (plat_time_us() >= next) { prof_dump(total); total = 0; next += 5000000; }
    }
}

/* ---- entry -------------------------------------------------------------------------------- */
int rally_main(void);

/* A window program (no console); --console opens one for the log. */
int main(int argc, char **argv)
{
    int i;
    char probe[MAX_PATH + 16];
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--console") && AllocConsole()) {
            freopen("CONOUT$", "w", stdout);
            freopen("CONOUT$", "w", stderr);
        }
    QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&s_t0);
    timeBeginPeriod(1);
    InitializeCriticalSection(&s_cs);
    SetUnhandledExceptionFilter(crash_filter);
    if (getenv("RALLY_SAMPLE")) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_mainthread, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        CreateThread(NULL, 0, prof_thread, (LPVOID)(INT_PTR)atoi(getenv("RALLY_SAMPLE")), 0, NULL);
    }
    find_data_dir();
    snprintf(probe, sizeof probe, "%sRALLYD3D.EXE", s_data_dir);
    if (!file_exists(probe)) {
        MessageBoxA(NULL, "Game files not found.\n\nPut this program in the converter's output folder, next to its "
                    "\"data\" folder (or in the game folder, next to RALLYD3D.EXE).", "Sega Rally Championship",
                    MB_OK | MB_ICONEXCLAMATION);
        return 1;
    }
    if (!plat_init()) { MessageBoxA(NULL, "Could not create an OpenGL window.", "Sega Rally", MB_OK); return 1; }
    return rally_main();
}
