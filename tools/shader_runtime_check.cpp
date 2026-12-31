// Creates every shader program given (raw bytecode files, as the lab's
// SS2VR_LAB_DUMP_VS=1 writes them) on this machine's Direct3D 9 and prints the
// ones it refuses. Meant for Microsoft's runtime: DXVK (every lab under Proton)
// takes programs Windows does not. The runtime itself checks programs, so a
// NULLREF device (no graphics card) is enough.
//   i686-w64-mingw32-g++ -O2 -static tools/shader_runtime_check.cpp -o check.exe -ld3d9
//   check.exe <folder>
#include <d3d9.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct Validator : IUnknown { // IDirect3DShaderValidator9 (undocumented, d3dx's own checker).
    virtual HRESULT WINAPI Begin(int(CALLBACK *)(const char *, UINT, DWORD, UINT, const char *, void *), void *, DWORD) = 0;
    virtual HRESULT WINAPI Instruction(const char *, UINT, const DWORD *, DWORD) = 0;
    virtual HRESULT WINAPI End() = 0;
};
static int CALLBACK report(const char *, UINT, DWORD, UINT instruction, const char *text, void *) {
    std::printf("    instruction %u: %s\n", instruction, text ? text : "?");
    return S_OK;
}
static int length(DWORD version, DWORD token) { // Operand tokens of an instruction.
    const DWORD op = token & 0xffff;
    if (op == 0xfffe) return int((token >> 16) & 0x7fff);
    if ((version & 0xffff) >= 0x0200) return int((token >> 24) & 0xf);
    if ((version >> 16) == 0xffff && (version & 0xff) == 4 && (op == 0x40 || op == 0x42)) return 2;
    if ((version >> 16) == 0xfffe) switch (op) {
        case 0x00: return 0;
        case 0x01: case 0x06: case 0x07: case 0x0e: case 0x0f: case 0x10: case 0x13: case 0x1f: case 0x4e: case 0x4f: return 2;
        case 0x04: return 4;
        case 0x51: return 5;
        default: return 3;
    }
    switch (op) {
        case 0x00: return 0;
        case 0x01: return 2;
        case 0x40: case 0x41: case 0x42: case 0x57: return 1;
        case 0x02: case 0x03: case 0x05: case 0x08: case 0x09: case 0x4c: case 0x59: return 3;
        case 0x04: case 0x12: case 0x50: case 0x58: return 4;
        case 0x51: return 5;
        default: return 2;
    }
}
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    HWND window = CreateWindowA("STATIC", "check", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = pp.BackBufferHeight = 16; pp.hDeviceWindow = window;
    IDirect3DDevice9 *d = nullptr;
    HRESULT hr = E_FAIL;
    const char *kind = "none";
    if (d3d) {
        hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &d); kind = "HAL";
        if (FAILED(hr)) { hr = d3d->CreateDevice(0, D3DDEVTYPE_NULLREF, window, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &d); kind = "NULLREF"; }
    }
    std::printf("device %s hr=%08lx\n", kind, hr);
    D3DCAPS9 caps{};
    if (d && SUCCEEDED(d->GetDeviceCaps(&caps)))
        std::printf("vs=%08lx ps=%08lx ps20 caps=%lx temps=%d static flow=%d slots=%d\n", caps.VertexShaderVersion, caps.PixelShaderVersion,
                    caps.PS20Caps.Caps, caps.PS20Caps.NumTemps, caps.PS20Caps.StaticFlowControlDepth, caps.PS20Caps.NumInstructionSlots);
    using Make = Validator *(WINAPI *)();
    const auto make = reinterpret_cast<Make>(GetProcAddress(GetModuleHandleA("d3d9.dll"), "Direct3DShaderValidatorCreate9"));
    std::printf("validator export %s\n", make ? "present" : "absent");
    WIN32_FIND_DATAA found{};
    const std::string folder = argv[1];
    HANDLE h = FindFirstFileA((folder + "\\*.bin").c_str(), &found);
    unsigned files = 0, refused = 0, invalid = 0;
    if (h != INVALID_HANDLE_VALUE) do {
        std::vector<DWORD> w;
        if (FILE *f = std::fopen((folder + "\\" + found.cFileName).c_str(), "rb")) {
            DWORD t; while (std::fread(&t, 4, 1, f) == 1) w.push_back(t); std::fclose(f);
        }
        if (w.size() < 2) continue;
        ++files;
        const bool vertex = (w[0] >> 16) == 0xfffe;
        HRESULT made = S_FALSE;
        if (d) {
            IUnknown *s = nullptr;
            made = vertex ? d->CreateVertexShader(w.data(), reinterpret_cast<IDirect3DVertexShader9 **>(&s))
                          : d->CreatePixelShader(w.data(), reinterpret_cast<IDirect3DPixelShader9 **>(&s));
            if (s) s->Release();
        }
        HRESULT valid = S_OK;
        const auto check = [&](bool print) {
            if (!make) return;
            Validator *v = make();
            if (!v) return;
            valid = v->Begin(print ? report : nullptr, nullptr, 0);
            auto feed = [&](const DWORD *at, DWORD n) { const HRESULT one = v->Instruction(nullptr, 0, at, n); if (SUCCEEDED(valid)) valid = one; };
            feed(&w[0], 1);
            for (size_t i = 1; i < w.size();) {
                if (w[i] == 0xffff) { feed(&w[i], 1); break; }
                const size_t n = 1 + size_t(length(w[0], w[i]));
                if (i + n > w.size()) break;
                if ((w[i] & 0xffff) != 0xfffe) feed(&w[i], DWORD(n));
                i += n;
            }
            const HRESULT end = v->End(); if (SUCCEEDED(valid)) valid = end;
            v->Release();
        };
        check(false);
        if (FAILED(made)) ++refused;
        if (FAILED(valid)) ++invalid;
        if (FAILED(made) || FAILED(valid)) {
            std::printf("%s %u words create=%08lx validator=%08lx\n", found.cFileName, unsigned(w.size()), made, valid);
            check(true);
        }
    } while (FindNextFileA(h, &found));
    std::printf("files=%u refused=%u invalid=%u\n", files, refused, invalid);
    return refused || invalid ? 1 : 0;
}
