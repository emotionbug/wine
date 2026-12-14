/* Compare the same public Win32 calls on Windows and both Wine builds. */
#define COBJMACROS
#include <windows.h>
#include <imm.h>
#include <initguid.h>
#include <dxgi.h>
#include <stdio.h>

static int failures, baseline, native;

static void check(const char *name, int passed)
{
    printf("%s %s\n", passed ? "PASS" : "FAIL", name);
    if (!passed) ++failures;
}

static HWND control(HWND parent, const WCHAR *class, DWORD style, int row)
{
    HWND hwnd = CreateWindowW(class, L"1234", WS_CHILD | WS_VISIBLE | WS_BORDER | style,
                              10, 10 + 40 * row, 420, 32, parent, NULL, NULL, NULL);
    if (!hwnd)
    {
        printf("CreateWindow row %d failed: %lu\n", row, GetLastError());
        ExitProcess(2);
    }
    return hwnd;
}

static int text_is(HWND hwnd, const WCHAR *expected)
{
    WCHAR text[64];
    int len = GetWindowTextW(hwnd, text, ARRAYSIZE(text)), i;
    printf("text:");
    for (i = 0; i < len; ++i) printf(" %04x", text[i]);
    printf("\n");
    return !lstrcmpW(text, expected);
}

static BOOL has_context(HWND hwnd)
{
    HIMC context = ImmGetContext(hwnd);
    if (!context) return FALSE;
    ImmReleaseContext(hwnd, context);
    return TRUE;
}

static void edits(HWND parent)
{
    HWND number = control(parent, L"Edit", ES_AUTOHSCROLL | ES_NUMBER, 0);
    HWND password = control(parent, L"Edit", ES_PASSWORD, 1);
    HWND plain = control(parent, L"Edit", 0, 2);
    HIMC context = ImmGetContext(plain), custom;

    SendMessageW(number, EM_SETSEL, 1, 3);
    SendMessageW(number, WM_CHAR, 'x', 1);
    SendMessageW(number, WM_CHAR, 0xd55c, 1);
    check("reject non-digits without changing selection", SendMessageW(number, EM_GETSEL, 0, 0) == MAKELONG(1, 3));
    SendMessageW(number, WM_CHAR, 0xff15, 1);
    SendMessageW(number, WM_CHAR, 0x0666, 1);
    check("fullwidth and Arabic-Indic digits", text_is(number, L"1\xff15\x0666" L"4"));
    SetWindowTextW(plain, L"\xd55c\xae00   \x65e5\x672c\x8a9e   \x4e2d\x6587   abc");
    if (!context)
    {
        if (native) puts("SKIP Windows has no active input context");
        else check("default input context", 0);
        return;
    }
    ImmReleaseContext(plain, context);
    check("password detaches IME", !has_context(password));
    SendMessageW(password, EM_SETPASSWORDCHAR, 0, 0);
    custom = ImmCreateContext();
    if (!custom) ExitProcess(2);
    check("unmask restores default context", ImmAssociateContext(password, custom) == context);
    SendMessageW(password, EM_SETREADONLY, TRUE, 0);
    check("read-only detaches IME", !has_context(password));
    SendMessageW(password, EM_SETPASSWORDCHAR, '*', 0);
    SendMessageW(password, EM_SETREADONLY, FALSE, 0);
    check("restriction overlap", !has_context(password));
    SendMessageW(password, EM_SETPASSWORDCHAR, 0, 0);
    check("restore application context", ImmAssociateContext(password, NULL) == custom);
    ImmDestroyContext(custom);
}

static void rich_edit(HWND parent)
{
    WCHAR preedit[] = {0xd55c, 0xd83d, 0xde43};
    HWND rich = control(parent, L"RichEdit20W", 0, 3);
    HWND modern = control(parent, L"RICHEDIT50W", ES_READONLY, 4);
    HIMC himc, old;

    SendMessageW(modern, EM_SETSEL, 1, 3);
    SendMessageW(modern, WM_IME_STARTCOMPOSITION, 0, 0);
    SendMessageW(modern, WM_IME_ENDCOMPOSITION, 0, 0);
    check("read-only RichEdit preserves selection", text_is(modern, L"1234") &&
          SendMessageW(modern, EM_GETSEL, 0, 0) == MAKELONG(1, 3));
    himc = ImmCreateContext();
    if (!himc)
    {
        if (native) puts("SKIP Windows cannot create an input context");
        else check("create composition context", 0);
        return;
    }
    old = ImmAssociateContext(rich, himc);
    if (ImmSetCompositionStringW(himc, SCS_SETSTR, preedit, sizeof(preedit), NULL, 0) &&
        ImmGetCompositionStringW(himc, GCS_COMPSTR, NULL, 0) == sizeof(preedit))
    {
        SendMessageW(rich, EM_SETLIMITTEXT, 6, 0);
        SendMessageW(rich, EM_SETSEL, 1, 1);
        SendMessageW(rich, WM_IME_STARTCOMPOSITION, 0, 0);
        SendMessageW(rich, WM_IME_COMPOSITION, preedit[0], GCS_COMPSTR);
        check("preedit at a surrogate boundary", text_is(rich, L"1\xd55c" L"234"));
        SendMessageW(rich, WM_IME_ENDCOMPOSITION, 0, 0);
        check("cancel only the preedit", text_is(rich, L"1234"));
    }
    else if (native) puts("SKIP current Windows IME does not accept SCS_SETSTR");
    else check("set composition string", 0);
    ImmAssociateContext(rich, old);
    ImmDestroyContext(himc);
}

/* The MinGW headers on the hosted runner don't include d3dkmthk.h. */
struct open_adapter
{
    WCHAR device_name[32];
    UINT adapter;
    LUID luid;
    UINT source;
};

struct wait_vblank
{
    UINT adapter, device, source;
};

static void video_source(const WCHAR *device_name)
{
    HMODULE gdi = GetModuleHandleA("gdi32.dll");
    LONG (WINAPI *open_display)(struct open_adapter *) = (void *)GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName");
    LONG (WINAPI *wait_display)(struct wait_vblank *) = (void *)GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent");
    LONG (WINAPI *close_display)(UINT *) = (void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {{DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name)}};
    struct open_adapter open = {0};
    struct wait_vblank wait;
    LONG status;

    if (!open_display || !close_display)
    {
        check("KMT adapter exports", 0);
        return;
    }
    lstrcpynW(open.device_name, device_name, ARRAYSIZE(open.device_name));
    status = open_display(&open);
    check("open output adapter", !status);
    if (status) return;
    name.header.adapterId = open.luid;
    name.header.id = open.source;
    status = DisplayConfigGetDeviceInfo(&name.header);
    printf("adapter %08lx:%08lx source %u: %#lx\n", open.luid.HighPart, open.luid.LowPart, open.source, status);
    check("VidPN source round-trip", !status && !lstrcmpiW(name.viewGdiDeviceName, device_name));
    if (wait_display)
    {
        wait.adapter = open.adapter;
        wait.device = 0;
        wait.source = open.source;
        status = wait_display(&wait);
        printf("KMT wait without device: %#lx\n", status);
        check("KMT wait without device", !status);
        wait.source = ~0u;
        status = wait_display(&wait);
        printf("KMT invalid source: %#lx\n", status);
        check("reject invalid VidPN source", status == (LONG)0xc000000d);
    }
    else check("KMT wait export", 0);
    check("close output adapter", !close_display(&open.adapter));
}

static void vblank(void)
{
    IDXGIFactory *factory;
    IDXGIAdapter *adapter;
    IDXGIOutput *output;
    DXGI_OUTPUT_DESC desc;
    LARGE_INTEGER start, end, freq;
    HRESULT hr;
    int i;

    hr = CreateDXGIFactory(&IID_IDXGIFactory, (void **)&factory);
    if (SUCCEEDED(hr))
    {
        hr = IDXGIFactory_EnumAdapters(factory, 0, &adapter);
        if (SUCCEEDED(hr))
        {
            hr = IDXGIAdapter_EnumOutputs(adapter, 0, &output);
            IDXGIAdapter_Release(adapter);
        }
        IDXGIFactory_Release(factory);
    }
    if (FAILED(hr))
    {
        printf("DXGI enumeration: %#lx\n", (unsigned long)hr);
        if (native && hr == DXGI_ERROR_NOT_FOUND) puts("SKIP no output in Windows session");
        else check("DXGI output", 0);
        return;
    }
    hr = IDXGIOutput_GetDesc(output, &desc);
    check("DXGI output on desktop", SUCCEEDED(hr) && desc.AttachedToDesktop);
    if (SUCCEEDED(hr) && desc.AttachedToDesktop) video_source(desc.DeviceName);
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    for (i = 0; i < 5; ++i)
        if ((hr = IDXGIOutput_WaitForVBlank(output)) != S_OK) break;
    QueryPerformanceCounter(&end);
    IDXGIOutput_Release(output);
    printf("%d waits: %.3f ms, hr %#lx\n", i, 1000.0 * (end.QuadPart - start.QuadPart) / freq.QuadPart, (unsigned long)hr);
    check("WaitForVBlank", i == 5);
}

/* Render only the synthetic client area, never the runner desktop. */
static int capture(HWND hwnd)
{
    BITMAPFILEHEADER header = {0};
    BITMAPINFO info = {{0}};
    HDC dc = GetDC(hwnd), mem = CreateCompatibleDC(dc);
    HBITMAP bitmap, old;
    void *bits;
    FILE *file;
    int ok = 0;
    RECT r;

    GetClientRect(hwnd, &r);
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = r.right;
    info.bmiHeader.biHeight = r.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    header.bfType = 0x4d42;
    header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
    header.bfSize = header.bfOffBits + 4 * r.right * r.bottom;
    bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (bitmap && mem)
    {
        old = SelectObject(mem, bitmap);
        SendMessageW(hwnd, WM_PRINT, (WPARAM)mem, PRF_CLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
        GdiFlush();
        if ((file = fopen("controls.bmp", "wb")))
        {
            ok = fwrite(&header, sizeof(header), 1, file) && fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, file) &&
                 fwrite(bits, header.bfSize - header.bfOffBits, 1, file);
            if (fclose(file)) ok = 0;
        }
        SelectObject(mem, old);
    }
    DeleteObject(bitmap);
    DeleteDC(mem);
    ReleaseDC(hwnd, dc);
    return ok;
}

int main(int argc, char **argv)
{
    HWND root;
    MSG msg;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) return 2;
    baseline = !strcmp(argv[1], "baseline");
    native = !strcmp(argv[1], "windows");
    printf("runtime: %s\n", argv[1]);
    if (!LoadLibraryW(L"riched20.dll") || !LoadLibraryW(L"msftedit.dll")) return 2;
    root = CreateWindowW(L"Static", L"", WS_POPUP | WS_VISIBLE, 50, 50, 440, 212, NULL, NULL, NULL, NULL);
    if (!root) return 2;
    if (!native && (argc != 3 || !GetModuleHandleA(argv[2])))
    {
        puts("Expected Wine display driver is not loaded");
        return 2;
    }
    edits(root);
    rich_edit(root);
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    if (!capture(root)) return 2;
    vblank();
    DestroyWindow(root);
    printf("%d mismatches%s\n", failures, baseline ? " (baseline, informational)" : "");
    return failures && !baseline;
}
