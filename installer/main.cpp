#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "resource.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#ifndef SH3DE_UNINSTALLER_ONLY
#define MINIZ_HEADER_FILE_ONLY
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

static constexpr float kLogicalW = 960.0f;
static constexpr float kLogicalH = 540.0f;
static constexpr uint64_t kExpectedSh3Size = 3338240ull;
static constexpr uint64_t kCanonOffset = 0x28A000ull;
static constexpr uint64_t kCanonLength = 675840ull;

static constexpr const char *kSha1Retail = "aa2aca6dba19bf510c9c2e92eefdc15e98266581";
static constexpr const char *kSha1Duck   = "d851669ef609b3164e3581aa8dcfbfaec866cb79";
static constexpr const char *kSha1Tail   = "9d77a777e874566b0464352533407a9c570ec952";

enum AppState {
    STATE_SETUP = 0,
    STATE_INSTALLING = 1,
    STATE_COMPLETE = 2,
    STATE_UNINSTALL = 3,
    STATE_UNINSTALL_DONE = 4,
};

enum ValidationKind {
    VAL_EMPTY = 0,
    VAL_VALID_RETAIL = 1,
    VAL_VALID_NOCD = 2,
    VAL_VALID_COMPAT = 3,
    VAL_VALID_REINSTALL = 4,
    VAL_NO_DIR = 5,
    VAL_NO_DATA = 6,
    VAL_NO_EXE = 7,
    VAL_BAD_HASH = 8,
};

struct Texture2D {
    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    int width = 0;
    int height = 0;

    void release() {
        if (srv) { srv->Release(); srv = nullptr; }
        if (tex) { tex->Release(); tex = nullptr; }
        width = 0;
        height = 0;
    }
};

struct ValidationResult {
    ValidationKind kind = VAL_EMPTY;
    bool valid = false;
    bool using_orig_backup = false;
    std::wstring source_exe;
    std::string sha1_full;
    std::string message;
};

struct ManifestData {
    std::wstring install_dir;
    bool replaced_sh3 = false;
    std::wstring desktop_lnk;
    std::wstring uninstall_lnk;
    std::vector<std::wstring> files;
};

struct AppContext {
    HWND hwnd = nullptr;
    HINSTANCE hinst = nullptr;
    float dpi_scale = 1.0f;
    bool should_close = false;
    bool pending_close_after_cancel = false;

    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    IDXGISwapChain *swapchain = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;

    Texture2D tex_bg;
    Texture2D tex_logo;
    Texture2D tex_glow;

    ImFont *font_serif_lg = nullptr;
    ImFont *font_serif_btn = nullptr;
    ImFont *font_sans = nullptr;
    ImFont *font_sans_sm = nullptr;
    ImFont *font_sans_bold = nullptr;

    AppState state = STATE_SETUP;
    float state_fade = 1.0f;
    bool intro_active = true;
    double intro_start_sec = 0.0;
    double app_start_sec = 0.0;
    double last_frame_sec = 0.0;

    char path_utf8[1024] = {};
    std::string last_validated_path;
    ValidationResult validation;
    bool opt_desktop_shortcut = true;
    bool opt_keep_original = false;
    std::string setup_notice;
    bool setup_notice_error = false;

    std::atomic<bool> worker_running{false};
    std::atomic<bool> cancel_requested{false};
    std::atomic<float> worker_progress{0.0f};
    std::atomic<int> worker_step{0};
    std::atomic<int> worker_outcome{0};
    std::mutex status_mtx;
    std::string live_step_label;
    std::string live_detail;
    std::string worker_error;
    std::wstring installed_launch_exe;
    std::wstring installed_dir;
    bool installed_replaced_sh3 = false;
    bool installed_desktop_lnk = false;
    double install_start_sec = 0.0;
    float smooth_progress = 0.0f;

    std::mutex proc_mtx;
    HANDLE active_child_proc = nullptr;
    std::thread worker_thread;

    std::wstring uninstall_dir;
    std::string uninstall_summary;
    bool uninstall_ok = false;
    bool schedule_self_delete = false;

    float hover_install = 0.0f;
    float hover_cancel = 0.0f;
    float hover_browse = 0.0f;
    float hover_launch = 0.0f;
    float hover_close_btn = 0.0f;
    float hover_min_win = 0.0f;
    float hover_close_win = 0.0f;
    float hover_cb_shortcut = 0.0f;
    float hover_cb_keep = 0.0f;
};

static AppContext g_app;

static double now_seconds() {
    static LARGE_INTEGER freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / static_cast<double>(freq.QuadPart);
}

static float clamp_f(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float ease_out_cubic(float t) {
    t = clamp_f(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

static float ease_in_out_cubic(float t) {
    t = clamp_f(t, 0.0f, 1.0f);
    return (t < 0.5f) ? (4.0f * t * t * t) : (1.0f - powf(-2.0f * t + 2.0f, 3.0f) * 0.5f);
}

static ImU32 rgba_u32(int r, int g, int b, float a) {
    int ia = static_cast<int>(clamp_f(a, 0.0f, 1.0f) * 255.0f + 0.5f);
    return IM_COL32(r, g, b, ia);
}

static std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

static std::string wide_to_utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

static std::wstring trim_path(std::wstring p) {
    while (!p.empty() && (p.front() == L' ' || p.front() == L'\t' || p.front() == L'"')) p.erase(p.begin());
    while (!p.empty() && (p.back() == L' ' || p.back() == L'\t' || p.back() == L'"')) p.pop_back();
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

static std::wstring to_lower_w(std::wstring s) {
    for (wchar_t &c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

static bool get_embedded_rcdata(int res_id, const uint8_t **out_data, size_t *out_size) {
    HRSRC hres = FindResourceW(g_app.hinst, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!hres) return false;
    DWORD sz = SizeofResource(g_app.hinst, hres);
    if (sz == 0) return false;
    HGLOBAL hglob = LoadResource(g_app.hinst, hres);
    if (!hglob) return false;
    void *ptr = LockResource(hglob);
    if (!ptr) return false;
    *out_data = static_cast<const uint8_t *>(ptr);
    *out_size = static_cast<size_t>(sz);
    return true;
}

static bool create_texture_rgba(const uint8_t *rgba, int w, int h, Texture2D &out) {
    out.release();
    if (!g_app.device || !rgba || w <= 0 || h <= 0) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = rgba;
    init.SysMemPitch = static_cast<UINT>(w * 4);

    if (FAILED(g_app.device->CreateTexture2D(&desc, &init, &out.tex))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels = 1;
    if (FAILED(g_app.device->CreateShaderResourceView(out.tex, &srv_desc, &out.srv))) {
        out.release();
        return false;
    }
    out.width = w;
    out.height = h;
    return true;
}

static bool load_texture_from_rcdata(int res_id, Texture2D &out) {
    const uint8_t *raw = nullptr;
    size_t sz = 0;
    if (!get_embedded_rcdata(res_id, &raw, &sz)) return false;
    int w = 0, h = 0, comp = 0;
    stbi_uc *pixels = stbi_load_from_memory(raw, static_cast<int>(sz), &w, &h, &comp, 4);
    if (!pixels) return false;
    bool ok = create_texture_rgba(pixels, w, h, out);
    stbi_image_free(pixels);
    return ok;
}

static void create_glow_texture(Texture2D &out) {
    const int kDim = 128;
    std::vector<uint8_t> buf(static_cast<size_t>(kDim * kDim * 4), 255u);
    for (int y = 0; y < kDim; y++) {
        for (int x = 0; x < kDim; x++) {
            float dx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kDim) * 2.0f - 1.0f;
            float dy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kDim) * 2.0f - 1.0f;
            float d = sqrtf(dx * dx + dy * dy);
            float t = clamp_f(1.0f - d, 0.0f, 1.0f);
            float a = t * t * (3.0f - 2.0f * t);
            a *= a;
            size_t idx = static_cast<size_t>((y * kDim + x) * 4);
            buf[idx + 0] = 255u;
            buf[idx + 1] = 255u;
            buf[idx + 2] = 255u;
            buf[idx + 3] = static_cast<uint8_t>(clamp_f(a, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    create_texture_rgba(buf.data(), kDim, kDim, out);
}

static bool read_pe_machine(const std::wstring &path, uint16_t &out_machine, uint64_t &out_size) {
    out_machine = 0;
    out_size = 0;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 0x100) {
        CloseHandle(h);
        return false;
    }
    out_size = static_cast<uint64_t>(fsz.QuadPart);
    uint8_t dos[64] = {};
    DWORD rd = 0;
    if (!ReadFile(h, dos, sizeof(dos), &rd, nullptr) || rd != sizeof(dos) || dos[0] != 'M' || dos[1] != 'Z') {
        CloseHandle(h);
        return false;
    }
    uint32_t pe_off = 0;
    memcpy(&pe_off, dos + 0x3C, sizeof(pe_off));
    if (pe_off + 24u > out_size) {
        CloseHandle(h);
        return false;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(pe_off);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return false;
    }
    uint8_t pe[6] = {};
    if (!ReadFile(h, pe, sizeof(pe), &rd, nullptr) || rd != sizeof(pe)) {
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) return false;
    memcpy(&out_machine, pe + 4, sizeof(out_machine));
    return true;
}

static bool compute_sha1_range(const std::wstring &path, uint64_t offset, uint64_t length, std::string &out_hex) {
    out_hex.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz)) {
        CloseHandle(h);
        return false;
    }
    uint64_t total_sz = static_cast<uint64_t>(fsz.QuadPart);
    if (offset > total_sz) {
        CloseHandle(h);
        return false;
    }
    uint64_t remaining = (length == 0) ? (total_sz - offset) : std::min(length, total_sz - offset);
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return false;
    }

    BCRYPT_ALG_HANDLE halg = nullptr;
    BCRYPT_HASH_HANDLE hhash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&halg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) >= 0) {
        DWORD obj_len = 0, cb = 0;
        if (BCryptGetProperty(halg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0) >= 0) {
            std::vector<uint8_t> hash_obj(obj_len);
            if (BCryptCreateHash(halg, &hhash, hash_obj.data(), obj_len, nullptr, 0, 0) >= 0) {
                std::vector<uint8_t> buf(65536);
                ok = true;
                while (remaining > 0) {
                    DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(buf.size(), remaining));
                    DWORD rd = 0;
                    if (!ReadFile(h, buf.data(), to_read, &rd, nullptr) || rd == 0) {
                        ok = false;
                        break;
                    }
                    if (BCryptHashData(hhash, buf.data(), rd, 0) < 0) {
                        ok = false;
                        break;
                    }
                    remaining -= rd;
                }
                if (ok) {
                    uint8_t digest[20] = {};
                    if (BCryptFinishHash(hhash, digest, sizeof(digest), 0) >= 0) {
                        static const char kHex[] = "0123456789abcdef";
                        out_hex.resize(40);
                        for (int i = 0; i < 20; i++) {
                            out_hex[static_cast<size_t>(i * 2 + 0)] = kHex[(digest[i] >> 4) & 0xF];
                            out_hex[static_cast<size_t>(i * 2 + 1)] = kHex[digest[i] & 0xF];
                        }
                    } else {
                        ok = false;
                    }
                }
                BCryptDestroyHash(hhash);
            }
        }
        BCryptCloseAlgorithmProvider(halg, 0);
    }
    CloseHandle(h);
    return ok;
}

static bool dir_exists_w(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static bool file_exists_w(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static ValidationResult validate_sh3_directory(const std::wstring &raw_dir) {
    ValidationResult res;
    std::wstring dir = trim_path(raw_dir);
    if (dir.empty()) {
        res.kind = VAL_EMPTY;
        res.message = "Select your Silent Hill 3 PC folder containing sh3.exe and data";
        return res;
    }
    if (!dir_exists_w(dir)) {
        res.kind = VAL_NO_DIR;
        res.message = "Selected directory does not exist";
        return res;
    }
    std::wstring data_dir = dir + L"\\data";
    if (!dir_exists_w(data_dir)) {
        res.kind = VAL_NO_DATA;
        res.message = "Missing data folder - select the root Silent Hill 3 directory";
        return res;
    }

    std::wstring sh3_exe = dir + L"\\sh3.exe";
    std::wstring sh3_orig = dir + L"\\sh3_orig.exe";
    std::wstring candidate;
    bool using_orig = false;

    uint16_t mach = 0;
    uint64_t fsz = 0;
    if (file_exists_w(sh3_exe) && read_pe_machine(sh3_exe, mach, fsz) && mach == 0x014Cu) {
        candidate = sh3_exe;
    } else if (file_exists_w(sh3_orig) && read_pe_machine(sh3_orig, mach, fsz) && mach == 0x014Cu) {
        candidate = sh3_orig;
        using_orig = true;
    } else if (file_exists_w(sh3_exe)) {
        res.kind = VAL_BAD_HASH;
        res.message = "sh3.exe is not a 32-bit Silent Hill 3 PC executable";
        return res;
    } else {
        res.kind = VAL_NO_EXE;
        res.message = "sh3.exe not found in selected directory";
        return res;
    }

    if (fsz != kExpectedSh3Size) {
        res.kind = VAL_BAD_HASH;
        res.message = "Unsupported sh3.exe size (expected 2003 PC build)";
        return res;
    }

    std::string full_sha1;
    std::string tail_sha1;
    if (!compute_sha1_range(candidate, 0, 0, full_sha1) ||
        !compute_sha1_range(candidate, kCanonOffset, kCanonLength, tail_sha1)) {
        res.kind = VAL_BAD_HASH;
        res.message = "Unable to read sh3.exe for SHA-1 verification";
        return res;
    }

    res.source_exe = candidate;
    res.sha1_full = full_sha1;
    res.using_orig_backup = using_orig;

    if (full_sha1 == kSha1Retail) {
        res.valid = true;
        res.kind = using_orig ? VAL_VALID_REINSTALL : VAL_VALID_RETAIL;
        res.message = using_orig
            ? "Valid Silent Hill 3 PC installation detected (sh3_orig.exe + data)"
            : "Valid Silent Hill 3 PC installation detected (sh3.exe + data)";
        return res;
    }
    if (full_sha1 == kSha1Duck) {
        res.valid = true;
        res.kind = using_orig ? VAL_VALID_REINSTALL : VAL_VALID_NOCD;
        res.message = using_orig
            ? "Valid Silent Hill 3 PC installation detected (sh3_orig.exe + data)"
            : "Valid Silent Hill 3 PC installation detected (sh3.exe + data)";
        return res;
    }
    if (tail_sha1 == kSha1Tail) {
        res.valid = true;
        res.kind = using_orig ? VAL_VALID_REINSTALL : VAL_VALID_COMPAT;
        res.message = "Valid Silent Hill 3 PC installation detected (compatible build)";
        return res;
    }

    res.kind = VAL_BAD_HASH;
    res.message = "Unsupported sh3.exe SHA-1 (expected Retail or DucK PC build)";
    return res;
}

static std::wstring detect_default_sh3_dir() {
    auto try_reg = [](HKEY root, const wchar_t *subkey, const wchar_t *val) -> std::wstring {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return {};
        wchar_t buf[MAX_PATH] = {};
        DWORD sz = sizeof(buf);
        DWORD type = 0;
        std::wstring out;
        if (RegQueryValueExW(hk, val, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            out = trim_path(buf);
        }
        RegCloseKey(hk);
        return out;
    };

    std::vector<std::wstring> candidates;
    wchar_t exe_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
        std::filesystem::path p(exe_path);
        candidates.push_back(p.parent_path().wstring());
    }
    const wchar_t *reg_keys[] = {
        L"SOFTWARE\\WOW6432Node\\Konami\\SILENT HILL 3",
        L"SOFTWARE\\Konami\\SILENT HILL 3",
    };
    const wchar_t *reg_vals[] = { L"InstallDir", L"Path", L"InstallPath" };
    for (const wchar_t *k : reg_keys) {
        for (const wchar_t *v : reg_vals) {
            std::wstring p1 = try_reg(HKEY_LOCAL_MACHINE, k, v);
            if (!p1.empty()) candidates.push_back(p1);
            std::wstring p2 = try_reg(HKEY_CURRENT_USER, k, v);
            if (!p2.empty()) candidates.push_back(p2);
        }
    }
    candidates.push_back(L"C:\\Program Files (x86)\\Konami\\SILENT HILL 3");
    candidates.push_back(L"C:\\Program Files\\Konami\\SILENT HILL 3");
    candidates.push_back(L"C:\\Games\\Silent Hill 3");
    candidates.push_back(L"D:\\Games\\Silent Hill 3");
    candidates.push_back(L"F:\\Games\\Silent Hill 3");

    for (const auto &c : candidates) {
        if (c.empty()) continue;
        ValidationResult r = validate_sh3_directory(c);
        if (r.valid) return trim_path(c);
    }
    return {};
}

static bool browse_for_folder(HWND owner, const std::wstring &initial_dir, std::wstring &out_dir) {
    IFileOpenDialog *dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || !dlg) return false;

    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dlg->SetTitle(L"Select Silent Hill 3 (2003 PC) Directory");

    if (!initial_dir.empty() && dir_exists_w(initial_dir)) {
        IShellItem *init_item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial_dir.c_str(), nullptr, IID_PPV_ARGS(&init_item))) && init_item) {
            dlg->SetFolder(init_item);
            init_item->Release();
        }
    }

    bool chosen = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem *item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                out_dir = trim_path(psz);
                CoTaskMemFree(psz);
                chosen = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return chosen;
}

static bool create_shortcut_lnk(const std::wstring &lnk_path,
                                const std::wstring &target_path,
                                const std::wstring &args,
                                const std::wstring &work_dir,
                                const std::wstring &icon_path,
                                const std::wstring &desc) {
    IShellLinkW *psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&psl));
    if (FAILED(hr) || !psl) return false;
    psl->SetPath(target_path.c_str());
    if (!args.empty()) psl->SetArguments(args.c_str());
    if (!work_dir.empty()) psl->SetWorkingDirectory(work_dir.c_str());
    if (!icon_path.empty()) psl->SetIconLocation(icon_path.c_str(), 0);
    if (!desc.empty()) psl->SetDescription(desc.c_str());

    IPersistFile *ppf = nullptr;
    bool ok = false;
    if (SUCCEEDED(psl->QueryInterface(IID_PPV_ARGS(&ppf))) && ppf) {
        ok = SUCCEEDED(ppf->Save(lnk_path.c_str(), TRUE));
        ppf->Release();
    }
    psl->Release();
    return ok;
}

static std::wstring get_desktop_folder() {
    PWSTR psz = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &psz)) && psz) {
        out = psz;
        CoTaskMemFree(psz);
    }
    return out;
}

static bool is_protected_rel_path(const std::wstring &rel) {
    std::wstring low = to_lower_w(rel);
    for (wchar_t &c : low) {
        if (c == L'/') c = L'\\';
    }
    if (low.empty()) return true;
    if (low.find(L"..") != std::wstring::npos) return true;
    if (low == L"data" || low.rfind(L"data\\", 0) == 0) return true;
    if (low == L"savedata" || low.rfind(L"savedata\\", 0) == 0) return true;
    if (low == L"sh3_orig.exe") return true;
    return false;
}

static bool read_manifest(const std::wstring &install_dir, ManifestData &out) {
    out = ManifestData{};
    out.install_dir = trim_path(install_dir);
    std::wstring mpath = out.install_dir + L"\\sh3de_manifest.txt";
    std::ifstream f(std::filesystem::path(mpath), std::ios::binary);
    if (!f.is_open()) return false;
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (key == "REPLACED_SH3") {
            out.replaced_sh3 = (val == "1");
        } else if (key == "DESKTOP_LNK") {
            out.desktop_lnk = utf8_to_wide(val);
        } else if (key == "UNINSTALL_LNK") {
            out.uninstall_lnk = utf8_to_wide(val);
        } else if (key == "FILE") {
            out.files.push_back(utf8_to_wide(val));
        }
    }
    return true;
}

static bool perform_uninstall(const std::wstring &raw_dir, std::string &out_summary, bool &out_self_delete) {
    out_summary.clear();
    out_self_delete = false;
    std::wstring dir = trim_path(raw_dir);
    if (dir.empty() || !dir_exists_w(dir)) {
        out_summary = "Target Silent Hill 3 directory was not found.";
        return false;
    }

    wchar_t self_buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self_buf, MAX_PATH);
    std::wstring self_low = to_lower_w(self_buf);

    ManifestData manifest;
    bool has_manifest = read_manifest(dir, manifest);

    std::vector<std::wstring> files_to_remove;
    if (has_manifest) {
        files_to_remove = manifest.files;
    } else {
        const wchar_t *known_files[] = {
            L"SH3_Definitive.exe",
            L"sh3_definitive.ini",
            L"SH3DE_Uninstall.exe",
            L"Uninstall_SH3DE.lnk",
            L"sl.interposer.dll",
            L"sl.common.dll",
            L"sl.dlss.dll",
            L"sl.dlss_g.dll",
            L"sl.reflex.dll",
            L"sl.pcl.dll",
            L"nvngx_dlss.dll",
            L"nvngx_dlssg.dll",
            L"amd_fidelityfx_loader_dx12.dll",
            L"amd_fidelityfx_upscaler_dx12.dll",
            L"amd_fidelityfx_framegeneration_dx12.dll",
            L"assets\\controller_ps.png",
            L"assets\\controller_xbox.png",
            L"assets\\kcet_4k.png",
            L"assets\\konami_4k.png",
            L"assets\\options_bg.png",
            L"assets\\remake_save_h.png",
            L"assets\\save_bg.jpg",
            L"assets\\sh3_definitive_logo.png",
            L"assets\\sh3_definitive_splash_4k.png",
            L"assets\\title_bg.png",
            L"assets\\warning_bg.png",
        };
        for (const wchar_t *kf : known_files) files_to_remove.emplace_back(kf);
    }

    int removed_count = 0;
    for (const auto &rel : files_to_remove) {
        if (is_protected_rel_path(rel)) continue;
        std::wstring low = to_lower_w(rel);
        if (low == L"sh3.exe") continue;
        std::wstring full = dir + L"\\" + rel;
        if (to_lower_w(full) == self_low) {
            out_self_delete = true;
            continue;
        }
        if (file_exists_w(full)) {
            if (DeleteFileW(full.c_str())) removed_count++;
        }
    }

    if ((has_manifest && manifest.replaced_sh3) || (!has_manifest && file_exists_w(dir + L"\\sh3_orig.exe"))) {
        std::wstring sh3_orig = dir + L"\\sh3_orig.exe";
        std::wstring sh3_exe = dir + L"\\sh3.exe";
        uint16_t orig_mach = 0;
        uint64_t orig_sz = 0;
        if (file_exists_w(sh3_orig) && read_pe_machine(sh3_orig, orig_mach, orig_sz) && orig_mach == 0x014Cu) {
            if (MoveFileExW(sh3_orig.c_str(), sh3_exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                removed_count++;
            }
        }
    }

    if (!manifest.desktop_lnk.empty() && file_exists_w(manifest.desktop_lnk)) {
        if (DeleteFileW(manifest.desktop_lnk.c_str())) removed_count++;
    } else {
        std::wstring dsk = get_desktop_folder();
        if (!dsk.empty()) {
            std::wstring lnk = dsk + L"\\Silent Hill 3 Definitive Edition.lnk";
            if (file_exists_w(lnk)) {
                if (DeleteFileW(lnk.c_str())) removed_count++;
            }
        }
    }

    std::wstring u_lnk = manifest.uninstall_lnk.empty() ? (dir + L"\\Uninstall_SH3DE.lnk") : manifest.uninstall_lnk;
    if (file_exists_w(u_lnk)) {
        if (DeleteFileW(u_lnk.c_str())) removed_count++;
    }

    std::wstring mpath = dir + L"\\sh3de_manifest.txt";
    if (file_exists_w(mpath)) {
        DeleteFileW(mpath.c_str());
    }

    std::wstring assets_dir = dir + L"\\assets";
    if (dir_exists_w(assets_dir)) {
        RemoveDirectoryW(assets_dir.c_str());
    }

    std::wstring tmp_dir = dir + L"\\.sh3de_tmp";
    if (dir_exists_w(tmp_dir)) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(tmp_dir), ec);
    }

    char msg[256] = {};
    snprintf(msg, sizeof(msg),
             "Removed %d Definitive Edition files. Original sh3.exe, data and savedata are untouched.",
             removed_count);
    out_summary = msg;
    return true;
}

static void launch_self_delete() {
    wchar_t self_buf[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, self_buf, MAX_PATH) == 0) return;
    std::wstring cmd = L"cmd.exe /C ping -n 2 127.0.0.1 >nul & del /F /Q \"";
    cmd += self_buf;
    cmd += L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');
    if (CreateProcessW(nullptr, cmd_mut.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

#ifndef SH3DE_UNINSTALLER_ONLY

static void set_live_status(int step, float progress, const std::string &step_label, const std::string &detail) {
    g_app.worker_step.store(step);
    g_app.worker_progress.store(clamp_f(progress, 0.0f, 1.0f));
    std::lock_guard<std::mutex> lk(g_app.status_mtx);
    g_app.live_step_label = step_label;
    g_app.live_detail = detail;
}

static bool write_file_bytes(const std::wstring &path, const void *data, size_t size) {
    std::error_code ec;
    std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint8_t *ptr = static_cast<const uint8_t *>(data);
    size_t rem = size;
    bool ok = true;
    while (rem > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 4u * 1024u * 1024u));
        DWORD wr = 0;
        if (!WriteFile(h, ptr, chunk, &wr, nullptr) || wr != chunk) {
            ok = false;
            break;
        }
        ptr += wr;
        rem -= wr;
    }
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

static bool write_canonical_slice(const std::wstring &src_exe, const std::wstring &out_canon) {
    HANDLE hi = CreateFileW(src_exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hi == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(kCanonOffset);
    if (!SetFilePointerEx(hi, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(hi);
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(kCanonLength));
    DWORD total_rd = 0;
    while (total_rd < buf.size()) {
        DWORD rd = 0;
        if (!ReadFile(hi, buf.data() + total_rd, static_cast<DWORD>(buf.size() - total_rd), &rd, nullptr) || rd == 0) {
            CloseHandle(hi);
            return false;
        }
        total_rd += rd;
    }
    CloseHandle(hi);
    return write_file_bytes(out_canon, buf.data(), buf.size());
}

static bool extract_zip_entry_to_file(mz_zip_archive *zip, int index, const std::wstring &dest_path) {
    size_t uncomp_size = 0;
    void *mem = mz_zip_reader_extract_to_heap(zip, static_cast<mz_uint>(index), &uncomp_size, 0);
    if (!mem) return false;
    bool ok = write_file_bytes(dest_path, mem, uncomp_size);
    mz_free(mem);
    return ok;
}

static bool run_xdelta3_patch(const std::wstring &xdelta_exe,
                              const std::wstring &canon_src,
                              const std::wstring &patch_file,
                              const std::wstring &out_file,
                              const std::wstring &work_dir,
                              std::string &out_err) {
    std::wstring cmd = L"\"";
    cmd += xdelta_exe;
    cmd += L"\" -d -f -s \"";
    cmd += canon_src;
    cmd += L"\" \"";
    cmd += patch_file;
    cmd += L"\" \"";
    cmd += out_file;
    cmd += L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    if (!CreateProcessW(xdelta_exe.c_str(), cmd_mut.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, work_dir.c_str(), &si, &pi)) {
        out_err = "Failed to launch xdelta3.exe for binary patching.";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_app.proc_mtx);
        g_app.active_child_proc = pi.hProcess;
    }

    bool cancelled = false;
    for (;;) {
        DWORD wait = WaitForSingleObject(pi.hProcess, 35);
        if (wait == WAIT_OBJECT_0) break;
        if (g_app.cancel_requested.load()) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            cancelled = true;
            break;
        }
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);

    {
        std::lock_guard<std::mutex> lk(g_app.proc_mtx);
        g_app.active_child_proc = nullptr;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (cancelled) {
        out_err = "Cancelled";
        return false;
    }
    if (exit_code != 0) {
        char ebuf[128] = {};
        snprintf(ebuf, sizeof(ebuf), "xdelta3 patching failed (exit code %lu).", static_cast<unsigned long>(exit_code));
        out_err = ebuf;
        return false;
    }
    return true;
}

static bool execute_install_pipeline(const std::wstring &target_dir_raw,
                                     bool create_desktop_lnk,
                                     bool keep_original_sh3) {
    std::wstring dir = trim_path(target_dir_raw);
    std::wstring tmp_dir = dir + L"\\.sh3de_tmp";
    std::vector<std::wstring> created_files_rel;
    std::vector<std::wstring> session_new_abs;
    std::wstring desktop_lnk_path;
    std::wstring uninstall_lnk_path;
    bool assets_created_by_us = !dir_exists_w(dir + L"\\assets");

    auto cleanup_partial = [&]() {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(tmp_dir), ec);
        for (auto it = session_new_abs.rbegin(); it != session_new_abs.rend(); ++it) {
            DeleteFileW(it->c_str());
        }
        if (!desktop_lnk_path.empty()) DeleteFileW(desktop_lnk_path.c_str());
        if (!uninstall_lnk_path.empty()) DeleteFileW(uninstall_lnk_path.c_str());
        if (assets_created_by_us) {
            RemoveDirectoryW((dir + L"\\assets").c_str());
        }
    };

    auto fail_with = [&](const std::string &err) -> bool {
        cleanup_partial();
        std::lock_guard<std::mutex> lk(g_app.status_mtx);
        g_app.worker_error = err;
        g_app.worker_outcome.store(g_app.cancel_requested.load() ? 2 : 3);
        return false;
    };

    set_live_status(0, 0.03f, "Verifying Silent Hill 3 installation...", "Checking sh3.exe SHA-1 and data folder");
    ValidationResult val = validate_sh3_directory(dir);
    if (!val.valid) return fail_with(val.message);
    if (g_app.cancel_requested.load()) return fail_with("Cancelled");

    const uint8_t *zip_mem = nullptr;
    size_t zip_size = 0;
    if (!get_embedded_rcdata(IDR_PAYLOAD_ZIP, &zip_mem, &zip_size)) {
        return fail_with("Embedded installation payload was not found inside SH3DE_Setup.exe.");
    }

    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, zip_mem, zip_size, 0)) {
        return fail_with("Failed to open embedded payload archive.");
    }

    auto close_zip = [&]() { mz_zip_reader_end(&zip); };

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(tmp_dir), ec);
    if (ec) {
        close_zip();
        return fail_with("Cannot write to target directory. Check folder permissions.");
    }
    set_live_status(0, 0.08f, "Verifying Silent Hill 3 installation...", "Verified Silent Hill 3 PC files");

    if (g_app.cancel_requested.load()) { close_zip(); return fail_with("Cancelled"); }

    set_live_status(1, 0.12f, "Patching executable (SH3_Definitive.exe)...", "Preparing xdelta3 patcher");
    int idx_xdelta = mz_zip_reader_locate_file(&zip, "xdelta3.exe", nullptr, 0);
    int idx_patch  = mz_zip_reader_locate_file(&zip, "sh3de.xdelta", nullptr, 0);
    if (idx_xdelta < 0 || idx_patch < 0) {
        close_zip();
        return fail_with("Payload is missing xdelta3.exe or sh3de.xdelta.");
    }

    std::wstring tmp_xdelta = tmp_dir + L"\\xdelta3.exe";
    std::wstring tmp_patch  = tmp_dir + L"\\sh3de.xdelta";
    std::wstring tmp_canon  = tmp_dir + L"\\sh3_canon.bin";
    std::wstring tmp_outexe = tmp_dir + L"\\SH3_Definitive.exe";

    if (!extract_zip_entry_to_file(&zip, idx_xdelta, tmp_xdelta) ||
        !extract_zip_entry_to_file(&zip, idx_patch, tmp_patch)) {
        close_zip();
        return fail_with("Failed to stage xdelta3 patch files.");
    }
    if (g_app.cancel_requested.load()) { close_zip(); return fail_with("Cancelled"); }

    set_live_status(1, 0.19f, "Patching executable (SH3_Definitive.exe)...", "Normalizing local sh3.exe source");
    if (!write_canonical_slice(val.source_exe, tmp_canon)) {
        close_zip();
        return fail_with("Failed to read source sh3.exe sections.");
    }
    if (g_app.cancel_requested.load()) { close_zip(); return fail_with("Cancelled"); }

    set_live_status(1, 0.24f, "Patching executable (SH3_Definitive.exe)...", "Applying xdelta3 binary patch");
    std::string xd_err;
    if (!run_xdelta3_patch(tmp_xdelta, tmp_canon, tmp_patch, tmp_outexe, tmp_dir, xd_err)) {
        close_zip();
        return fail_with(xd_err);
    }

    uint16_t out_mach = 0;
    uint64_t out_sz = 0;
    if (!read_pe_machine(tmp_outexe, out_mach, out_sz) || out_mach != 0x8664u || out_sz < 1024ull * 1024ull) {
        close_zip();
        return fail_with("Patched SH3_Definitive.exe failed PE64 integrity verification.");
    }

    std::wstring final_de_exe = dir + L"\\SH3_Definitive.exe";
    bool had_de_exe = file_exists_w(final_de_exe);
    if (!MoveFileExW(tmp_outexe.c_str(), final_de_exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        close_zip();
        return fail_with("Failed to write SH3_Definitive.exe (close the game if it is running).");
    }
    if (!had_de_exe) session_new_abs.push_back(final_de_exe);
    created_files_rel.push_back(L"SH3_Definitive.exe");

    std::filesystem::remove_all(std::filesystem::path(tmp_dir), ec);
    set_live_status(1, 0.34f, "Patching executable (SH3_Definitive.exe)...", "Patched SH3_Definitive.exe");

    if (g_app.cancel_requested.load()) { close_zip(); return fail_with("Cancelled"); }

    mz_uint num_entries = mz_zip_reader_get_num_files(&zip);
    std::vector<int> asset_indices;
    std::vector<int> runtime_indices;
    for (mz_uint i = 0; i < num_entries; i++) {
        if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
        std::string name(st.m_filename);
        if (name == "xdelta3.exe" || name == "sh3de.xdelta") continue;
        if (name.find("..") != std::string::npos) continue;
        if (name.rfind("assets/", 0) == 0 || name.rfind("assets\\", 0) == 0) {
            asset_indices.push_back(static_cast<int>(i));
        } else {
            runtime_indices.push_back(static_cast<int>(i));
        }
    }

    set_live_status(2, 0.36f, "Extracting HD UI & Splash Assets...", "Installing 4K splash and menu textures");
    for (size_t k = 0; k < asset_indices.size(); k++) {
        if (g_app.cancel_requested.load()) { close_zip(); return fail_with("Cancelled"); }
        mz_zip_archive_file_stat st{};
        mz_zip_reader_file_stat(&zip, static_cast<mz_uint>(asset_indices[k]), &st);
        std::string rel_u8(st.m_filename);
        for (char &c : rel_u8) if (c == '/') c = '\\';
        std::wstring rel_w = utf8_to_wide(rel_u8);
        std::wstring dst = dir + L"\\" + rel_w;
        float frac = asset_indices.empty() ? 1.0f : static_cast<float>(k + 1) / static_cast<float>(asset_indices.size());
        set_live_status(2, 0.36f + frac * 0.20f, "Extracting HD UI & Splash Assets...", "Extracting " + rel_u8);
        bool existed = file_exists_w(dst);
        if (!extract_zip_entry_to_file(&zip, asset_indices[k], dst)) {
            close_zip();
            return fail_with("Failed to extract asset: " + rel_u8);
        }
        if (!existed) session_new_abs.push_back(dst);
        created_files_rel.push_back(rel_w);
    }

    set_live_status(3, 0.58f, "Installing DirectX 12 & Upscaling Libraries...", "Extracting Streamline & FidelityFX libraries");
    for (size_t k = 0; k < runtime_indices.size(); k++) {
        if (g_app.cancel_requested.load()) { close_zip(); return fail_with("Cancelled"); }
        mz_zip_archive_file_stat st{};
        mz_zip_reader_file_stat(&zip, static_cast<mz_uint>(runtime_indices[k]), &st);
        std::string rel_u8(st.m_filename);
        for (char &c : rel_u8) if (c == '/') c = '\\';
        std::wstring rel_w = utf8_to_wide(rel_u8);
        if (is_protected_rel_path(rel_w) || to_lower_w(rel_w) == L"sh3.exe") continue;
        std::wstring dst = dir + L"\\" + rel_w;
        float frac = runtime_indices.empty() ? 1.0f : static_cast<float>(k + 1) / static_cast<float>(runtime_indices.size());
        set_live_status(3, 0.58f + frac * 0.32f, "Installing DirectX 12 & Upscaling Libraries...", "Installing " + rel_u8);
        bool existed = file_exists_w(dst);
        if (to_lower_w(rel_w) == L"sh3_definitive.ini" && existed) {
            created_files_rel.push_back(rel_w);
            continue;
        }
        if (!extract_zip_entry_to_file(&zip, runtime_indices[k], dst)) {
            close_zip();
            return fail_with("Failed to extract library: " + rel_u8);
        }
        if (!existed) session_new_abs.push_back(dst);
        created_files_rel.push_back(rel_w);
    }

    close_zip();

    if (g_app.cancel_requested.load()) return fail_with("Cancelled");

    set_live_status(4, 0.92f, "Creating Shortcuts...", "Finalizing executable and shortcuts");

    bool replaced_sh3 = false;
    std::wstring launch_exe = final_de_exe;
    if (!keep_original_sh3) {
        std::wstring sh3_exe = dir + L"\\sh3.exe";
        std::wstring sh3_orig = dir + L"\\sh3_orig.exe";
        if (!file_exists_w(sh3_orig)) {
            if (!MoveFileExW(sh3_exe.c_str(), sh3_orig.c_str(), 0)) {
                return fail_with("Failed to back up original sh3.exe to sh3_orig.exe.");
            }
        }
        if (!MoveFileExW(final_de_exe.c_str(), sh3_exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return fail_with("Failed to install SH3 Definitive Edition as sh3.exe.");
        }
        replaced_sh3 = true;
        launch_exe = sh3_exe;
    }

    std::wstring icon_target = file_exists_w(dir + L"\\SH3DE_Uninstall.exe") ? (dir + L"\\SH3DE_Uninstall.exe") : launch_exe;

    if (create_desktop_lnk) {
        std::wstring desktop = get_desktop_folder();
        if (!desktop.empty()) {
            desktop_lnk_path = desktop + L"\\Silent Hill 3 Definitive Edition.lnk";
            create_shortcut_lnk(desktop_lnk_path, launch_exe, L"", dir, icon_target, L"Silent Hill 3: Definitive Edition");
        }
    }

    std::wstring uninst_exe = dir + L"\\SH3DE_Uninstall.exe";
    uninstall_lnk_path = dir + L"\\Uninstall_SH3DE.lnk";
    if (file_exists_w(uninst_exe)) {
        std::wstring uargs = L"--uninstall \"" + dir + L"\"";
        create_shortcut_lnk(uninstall_lnk_path, uninst_exe, uargs, dir, uninst_exe, L"Uninstall Silent Hill 3: Definitive Edition");
    } else {
        wchar_t self_exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self_exe, MAX_PATH);
        std::wstring uargs = L"--uninstall \"" + dir + L"\"";
        create_shortcut_lnk(uninstall_lnk_path, self_exe, uargs, dir, self_exe, L"Uninstall Silent Hill 3: Definitive Edition");
    }

    std::string manifest_txt;
    manifest_txt += "INSTALL_DIR=" + wide_to_utf8(dir) + "\n";
    manifest_txt += std::string("REPLACED_SH3=") + (replaced_sh3 ? "1\n" : "0\n");
    if (!desktop_lnk_path.empty()) manifest_txt += "DESKTOP_LNK=" + wide_to_utf8(desktop_lnk_path) + "\n";
    manifest_txt += "UNINSTALL_LNK=" + wide_to_utf8(uninstall_lnk_path) + "\n";
    for (const auto &rel : created_files_rel) {
        manifest_txt += "FILE=" + wide_to_utf8(rel) + "\n";
    }
    write_file_bytes(dir + L"\\sh3de_manifest.txt", manifest_txt.data(), manifest_txt.size());

    {
        std::lock_guard<std::mutex> lk(g_app.status_mtx);
        g_app.installed_launch_exe = launch_exe;
        g_app.installed_dir = dir;
        g_app.installed_replaced_sh3 = replaced_sh3;
        g_app.installed_desktop_lnk = !desktop_lnk_path.empty();
    }
    set_live_status(5, 1.0f, "Installation complete.", "Silent Hill 3: Definitive Edition is ready");
    g_app.worker_outcome.store(1);
    return true;
}

static void start_install_worker() {
    if (g_app.worker_running.load()) return;
    if (g_app.worker_thread.joinable()) g_app.worker_thread.join();

    g_app.cancel_requested.store(false);
    g_app.worker_outcome.store(0);
    g_app.worker_progress.store(0.0f);
    g_app.worker_step.store(0);
    g_app.smooth_progress = 0.0f;
    g_app.install_start_sec = now_seconds();
    g_app.setup_notice.clear();
    g_app.setup_notice_error = false;
    g_app.state = STATE_INSTALLING;
    g_app.state_fade = 0.0f;

    std::wstring dir = utf8_to_wide(g_app.path_utf8);
    bool desktop = g_app.opt_desktop_shortcut;
    bool keep_orig = g_app.opt_keep_original;

    g_app.worker_running.store(true);
    g_app.worker_thread = std::thread([dir, desktop, keep_orig]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        execute_install_pipeline(dir, desktop, keep_orig);
        CoUninitialize();
        g_app.worker_running.store(false);
    });
}

#endif

static void request_cancel_install() {
    g_app.cancel_requested.store(true);
    std::lock_guard<std::mutex> lk(g_app.proc_mtx);
    if (g_app.active_child_proc) {
        TerminateProcess(g_app.active_child_proc, 1);
    }
}

static void draw_glow(ImDrawList *dl, float cx, float cy, float half_w, float half_h, ImU32 col) {
    if (!g_app.tex_glow.srv) return;
    dl->AddImage((ImTextureID)(intptr_t)g_app.tex_glow.srv,
                 ImVec2(cx - half_w, cy - half_h),
                 ImVec2(cx + half_w, cy + half_h),
                 ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
}

static void draw_tracked_text(ImDrawList *dl, ImFont *font, float font_size,
                              ImVec2 pos, ImU32 col, const char *text, float tracking) {
    if (!font || !text) return;
    float x = pos.x;
    const char *p = text;
    while (*p) {
        char ch[2] = { *p, 0 };
        dl->AddText(font, font_size, ImVec2(x, pos.y), col, ch);
        ImVec2 sz = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, ch);
        x += sz.x + tracking;
        ++p;
    }
}

static float measure_tracked_text(ImFont *font, float font_size, const char *text, float tracking) {
    if (!font || !text || !*text) return 0.0f;
    float w = 0.0f;
    const char *p = text;
    while (*p) {
        char ch[2] = { *p, 0 };
        w += font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, ch).x;
        if (*(p + 1)) w += tracking;
        ++p;
    }
    return w;
}

static bool draw_primary_button(ImDrawList *dl, const char *id, const char *label,
                                float lx, float ly, float lw, float lh,
                                bool enabled, float &hover_anim, float alpha, float dt) {
    float s = g_app.dpi_scale;
    ImVec2 p0(lx * s, ly * s);
    ImVec2 p1((lx + lw) * s, (ly + lh) * s);

    ImGui::SetCursorScreenPos(p0);
    bool clicked = false;
    bool hovered = false;
    if (enabled && alpha > 0.35f) {
        clicked = ImGui::InvisibleButton(id, ImVec2(lw * s, lh * s));
        hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    float target = (enabled && hovered) ? 1.0f : 0.0f;
    hover_anim += (target - hover_anim) * clamp_f(dt * 11.0f, 0.0f, 1.0f);

    float bar_h = 26.0f * s;
    float bar_y0 = p0.y + (lh * s - bar_h) * 0.5f;
    float bar_w = 3.0f * s;

    ImU32 bar_col = enabled
        ? rgba_u32(static_cast<int>(214 + hover_anim * 34),
                   static_cast<int>(94 + hover_anim * 40),
                   static_cast<int>(46 + hover_anim * 24),
                   alpha * (0.90f + 0.10f * hover_anim))
        : rgba_u32(118, 76, 62, alpha * 0.36f);

    dl->AddRectFilled(ImVec2(p0.x, bar_y0), ImVec2(p0.x + bar_w, bar_y0 + bar_h), bar_col);

    float font_px = 19.5f * s;
    float tracking = 2.0f * s;
    ImU32 txt_col = enabled
        ? rgba_u32(static_cast<int>(236 + 19 * hover_anim),
                   static_cast<int>(224 + 24 * hover_anim),
                   static_cast<int>(214 + 24 * hover_anim),
                   alpha * (0.90f + 0.10f * hover_anim))
        : rgba_u32(142, 128, 118, alpha * 0.48f);

    float tx = p0.x + 16.0f * s;
    float ty = p0.y + (lh * s - font_px) * 0.5f - 1.0f * s;
    draw_tracked_text(dl, g_app.font_serif_btn, font_px, ImVec2(tx, ty), txt_col, label, tracking);

    return enabled && clicked;
}

static bool draw_text_button(ImDrawList *dl, const char *id, const char *label,
                             ImFont *font, float font_logical_px,
                             float lx, float ly,
                             ImVec4 col_idle, ImVec4 col_hover,
                             bool enabled, float &hover_anim, float alpha, float dt) {
    float s = g_app.dpi_scale;
    float fpx = font_logical_px * s;
    ImVec2 tsz = font->CalcTextSizeA(fpx, FLT_MAX, 0.0f, label);
    float pad_x = 10.0f * s;
    float pad_y = 6.0f * s;
    ImVec2 p0(lx * s - pad_x, ly * s - pad_y);
    ImVec2 sz(tsz.x + pad_x * 2.0f, tsz.y + pad_y * 2.0f);

    ImGui::SetCursorScreenPos(p0);
    bool clicked = false;
    bool hovered = false;
    if (enabled && alpha > 0.35f) {
        clicked = ImGui::InvisibleButton(id, sz);
        hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    float target = (enabled && hovered) ? 1.0f : 0.0f;
    hover_anim += (target - hover_anim) * clamp_f(dt * 12.0f, 0.0f, 1.0f);

    float r = col_idle.x + (col_hover.x - col_idle.x) * hover_anim;
    float g = col_idle.y + (col_hover.y - col_idle.y) * hover_anim;
    float b = col_idle.z + (col_hover.z - col_idle.z) * hover_anim;
    float a = (col_idle.w + (col_hover.w - col_idle.w) * hover_anim) * alpha * (enabled ? 1.0f : 0.42f);

    dl->AddText(font, fpx, ImVec2(lx * s, ly * s),
                rgba_u32(static_cast<int>(r * 255.0f), static_cast<int>(g * 255.0f), static_cast<int>(b * 255.0f), a),
                label);
    return enabled && clicked;
}

static bool draw_sh3_checkbox(ImDrawList *dl, const char *id, const char *label,
                              float lx, float ly, bool &value, float &hover_anim, float alpha, float dt) {
    float s = g_app.dpi_scale;
    float box = 14.0f * s;
    float fpx = 14.5f * s;
    ImVec2 tsz = g_app.font_sans->CalcTextSizeA(fpx, FLT_MAX, 0.0f, label);
    float total_w = box + 12.0f * s + tsz.x + 8.0f * s;
    float total_h = 22.0f * s;

    ImVec2 p0(lx * s, ly * s);
    ImGui::SetCursorScreenPos(p0);
    bool clicked = false;
    bool hovered = false;
    if (alpha > 0.35f) {
        clicked = ImGui::InvisibleButton(id, ImVec2(total_w, total_h));
        hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    if (clicked) value = !value;

    float target = hovered ? 1.0f : 0.0f;
    hover_anim += (target - hover_anim) * clamp_f(dt * 12.0f, 0.0f, 1.0f);

    float by = p0.y + (total_h - box) * 0.5f;
    ImVec2 b0(p0.x, by);
    ImVec2 b1(p0.x + box, by + box);

    dl->AddRectFilled(b0, b1, rgba_u32(18, 11, 8, alpha * (0.68f + 0.16f * hover_anim)), 1.5f * s);
    ImU32 border = value
        ? rgba_u32(236, 112, 52, alpha * (0.88f + 0.12f * hover_anim))
        : rgba_u32(180, 146, 124, alpha * (0.42f + 0.34f * hover_anim));
    dl->AddRect(b0, b1, border, 1.5f * s, 0, 1.1f * s);

    if (value) {
        float inset = 2.6f * s;
        dl->AddRectFilled(
            ImVec2(b0.x + inset, b0.y + inset),
            ImVec2(b1.x - inset, b1.y - inset),
            rgba_u32(224, 96, 44, alpha * 0.96f));
    }

    ImU32 tcol = rgba_u32(static_cast<int>(212 + 30 * hover_anim),
                          static_cast<int>(196 + 32 * hover_anim),
                          static_cast<int>(184 + 32 * hover_anim),
                          alpha * (0.88f + 0.12f * hover_anim));
    dl->AddText(g_app.font_sans, fpx, ImVec2(p0.x + box + 12.0f * s, p0.y + (total_h - tsz.y) * 0.5f), tcol, label);
    return clicked;
}

static void draw_chevron_shape(ImDrawList *dl, float x, float cy, float depth, float half_h, float thick, ImU32 col) {
    ImVec2 q1[4] = {
        ImVec2(x, cy - half_h),
        ImVec2(x + thick, cy - half_h),
        ImVec2(x + depth + thick, cy),
        ImVec2(x + depth, cy),
    };
    ImVec2 q2[4] = {
        ImVec2(x + depth, cy),
        ImVec2(x + depth + thick, cy),
        ImVec2(x + thick, cy + half_h),
        ImVec2(x, cy + half_h),
    };
    dl->AddConvexPolyFilled(q1, 4, col);
    dl->AddConvexPolyFilled(q2, 4, col);
}

static void draw_chevron_progress(ImDrawList *dl, float lx, float ly, float lw, float lh,
                                  float progress, float alpha, double time_sec, bool active) {
    float s = g_app.dpi_scale;
    const int kCount = 26;
    float spacing = (lw * s) / static_cast<float>(kCount);
    float depth = spacing * 0.52f;
    float thick = spacing * 0.24f;
    float half_h = (lh * 0.44f) * s;
    float cy = (ly + lh * 0.5f) * s;
    float base_x = lx * s;
    float clamped = clamp_f(progress, 0.0f, 1.0f);

    for (int i = 0; i < kCount; i++) {
        float x = base_x + static_cast<float>(i) * spacing;
        float fill = clamp_f(clamped * static_cast<float>(kCount) - static_cast<float>(i), 0.0f, 1.0f);

        draw_chevron_shape(dl, x, cy, depth, half_h, thick, rgba_u32(156, 128, 112, alpha * 0.18f));

        if (fill > 0.001f) {
            float g = static_cast<float>(i) / static_cast<float>(kCount - 1);
            float wave = active ? (0.5f + 0.5f * sinf(static_cast<float>(time_sec) * 5.2f - static_cast<float>(i) * 0.42f)) : 0.35f;
            float r = 200.0f + 55.0f * g + 16.0f * wave;
            float gr = 56.0f + 86.0f * g + 26.0f * wave;
            float b = 28.0f + 40.0f * g + 14.0f * wave;
            int ir = static_cast<int>(clamp_f(r, 0.0f, 255.0f));
            int ig = static_cast<int>(clamp_f(gr, 0.0f, 255.0f));
            int ib = static_cast<int>(clamp_f(b, 0.0f, 255.0f));

            draw_glow(dl, x + depth * 0.65f, cy, spacing * 1.15f, half_h * 2.1f,
                      rgba_u32(ir, ig, ib, alpha * fill * (0.20f + 0.16f * wave)));
            draw_chevron_shape(dl, x, cy, depth, half_h, thick, rgba_u32(ir, ig, ib, alpha * (0.35f + 0.65f * fill)));
        }
    }
}

static void draw_checkmark(ImDrawList *dl, float cx, float cy, float size, ImU32 col) {
    ImVec2 pts[3] = {
        ImVec2(cx - size * 0.45f, cy + size * 0.02f),
        ImVec2(cx - size * 0.10f, cy + size * 0.38f),
        ImVec2(cx + size * 0.50f, cy - size * 0.34f),
    };
    dl->AddPolyline(pts, 3, col, ImDrawFlags_None, size * 0.22f);
}

static void draw_window_chrome(ImDrawList *dl, float alpha, float dt) {
    float s = g_app.dpi_scale;
    dl->AddRect(ImVec2(0.0f, 0.0f), ImVec2(kLogicalW * s, kLogicalH * s),
                rgba_u32(185, 130, 98, alpha * 0.14f), 0.0f, 0, 1.0f * s);

    auto draw_ctrl = [&](const char *id, float lx, float ly, bool is_close, float &hanim) -> bool {
        float w = 30.0f * s;
        float h = 24.0f * s;
        ImVec2 p0(lx * s, ly * s);
        ImGui::SetCursorScreenPos(p0);
        bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
        bool hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        hanim += ((hovered ? 1.0f : 0.0f) - hanim) * clamp_f(dt * 14.0f, 0.0f, 1.0f);

        float cx = p0.x + w * 0.5f;
        float cy = p0.y + h * 0.5f;
        if (hanim > 0.01f) {
            draw_glow(dl, cx, cy, 18.0f * s, 14.0f * s,
                      is_close ? rgba_u32(214, 66, 36, hanim * 0.30f * alpha)
                               : rgba_u32(226, 175, 142, hanim * 0.18f * alpha));
        }

        ImU32 col = is_close
            ? rgba_u32(static_cast<int>(210 + 45 * hanim),
                       static_cast<int>(192 - 28 * hanim),
                       static_cast<int>(180 - 65 * hanim),
                       alpha * (0.58f + 0.42f * hanim))
            : rgba_u32(static_cast<int>(210 + 42 * hanim),
                       static_cast<int>(194 + 44 * hanim),
                       static_cast<int>(182 + 46 * hanim),
                       alpha * (0.56f + 0.44f * hanim));

        float r = 5.0f * s;
        if (is_close) {
            dl->AddLine(ImVec2(cx - r, cy - r), ImVec2(cx + r, cy + r), col, 1.35f * s);
            dl->AddLine(ImVec2(cx + r, cy - r), ImVec2(cx - r, cy + r), col, 1.35f * s);
        } else {
            dl->AddLine(ImVec2(cx - r, cy + 1.0f * s), ImVec2(cx + r, cy + 1.0f * s), col, 1.35f * s);
        }
        return clicked;
    };

    if (draw_ctrl("##win_min", 884.0f, 14.0f, false, g_app.hover_min_win)) {
        ShowWindow(g_app.hwnd, SW_MINIMIZE);
    }
    if (draw_ctrl("##win_close", 918.0f, 14.0f, true, g_app.hover_close_win)) {
        if (g_app.worker_running.load()) {
            request_cancel_install();
            g_app.pending_close_after_cancel = true;
        } else {
            g_app.should_close = true;
        }
    }
}

static void draw_card_background(ImDrawList *dl, float card_alpha) {
    float s = g_app.dpi_scale;
    float W = kLogicalW * s;
    float H = kLogicalH * s;
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(W, H), IM_COL32(6, 4, 4, 255));

    if (g_app.tex_bg.srv && card_alpha > 0.001f) {
        float nat_w = H * (static_cast<float>(g_app.tex_bg.width) / static_cast<float>(g_app.tex_bg.height));
        float heather_target_x = 668.0f * s;
        float main_x0 = heather_target_x - nat_w * 0.5f;
        float main_x1 = main_x0 + nat_w;
        ImU32 tint = rgba_u32(255, 255, 255, card_alpha);

        if (main_x0 > 0.0f) {
            float u_mirror = clamp_f(main_x0 / nat_w, 0.0f, 0.35f);
            dl->AddImage((ImTextureID)(intptr_t)g_app.tex_bg.srv,
                         ImVec2(0.0f, 0.0f), ImVec2(main_x0, H),
                         ImVec2(u_mirror, 0.0f), ImVec2(0.0f, 1.0f), tint);
        }

        float u_right = clamp_f((W - main_x0) / nat_w, 0.0f, 1.0f);
        dl->AddImage((ImTextureID)(intptr_t)g_app.tex_bg.srv,
                     ImVec2(main_x0, 0.0f), ImVec2(std::min(W, main_x1), H),
                     ImVec2(0.0f, 0.0f), ImVec2(u_right, 1.0f), tint);

        ImU32 c0 = rgba_u32(7, 5, 4, 0.94f * card_alpha);
        ImU32 c1 = rgba_u32(9, 6, 4, 0.89f * card_alpha);
        ImU32 c2 = rgba_u32(11, 6, 4, 0.64f * card_alpha);
        ImU32 c3 = rgba_u32(11, 6, 4, 0.00f);

        dl->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(320.0f * s, H), c0, c1, c1, c0);
        dl->AddRectFilledMultiColor(ImVec2(320.0f * s, 0.0f), ImVec2(485.0f * s, H), c1, c2, c2, c1);
        dl->AddRectFilledMultiColor(ImVec2(485.0f * s, 0.0f), ImVec2(620.0f * s, H), c2, c3, c3, c2);

        ImU32 vt = rgba_u32(6, 4, 3, 0.50f * card_alpha);
        ImU32 v0 = rgba_u32(6, 4, 3, 0.00f);
        dl->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(W, 48.0f * s), vt, vt, v0, v0);
        dl->AddRectFilledMultiColor(ImVec2(0.0f, H - 56.0f * s), ImVec2(W, H), v0, v0, vt, vt);
        dl->AddRectFilledMultiColor(ImVec2(W - 60.0f * s, 0.0f), ImVec2(W, H), v0, rgba_u32(6, 4, 3, 0.42f * card_alpha), rgba_u32(6, 4, 3, 0.42f * card_alpha), v0);
    }

    if (g_app.tex_logo.srv && card_alpha > 0.001f) {
        float logo_w = 308.0f * s;
        float logo_h = logo_w * (static_cast<float>(g_app.tex_logo.height) / static_cast<float>(g_app.tex_logo.width));
        float lx = 46.0f * s;
        float ly = 36.0f * s;
        draw_glow(dl, lx + logo_w * 0.45f, ly + logo_h * 0.55f,
                  logo_w * 0.65f, logo_h * 0.85f, rgba_u32(165, 58, 28, 0.14f * card_alpha));
        dl->AddImage((ImTextureID)(intptr_t)g_app.tex_logo.srv,
                     ImVec2(lx, ly), ImVec2(lx + logo_w, ly + logo_h),
                     ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                     rgba_u32(255, 252, 248, card_alpha));
    }

    const char *sub = (g_app.state == STATE_UNINSTALL || g_app.state == STATE_UNINSTALL_DONE)
        ? "DEFINITIVE EDITION   -   UNINSTALL"
        : "DEFINITIVE EDITION   -   SETUP";
    draw_tracked_text(dl, g_app.font_sans_sm, 11.2f * s,
                      ImVec2(48.0f * s, 126.0f * s),
                      rgba_u32(158, 136, 122, 0.82f * card_alpha), sub, 1.7f * s);
}

static LRESULT CALLBACK splash_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
        (msg == WM_KEYDOWN && (wp == VK_SPACE || wp == VK_RETURN || wp == VK_ESCAPE))) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 1);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void show_transparent_logo_splash(HINSTANCE hInstance, float dpi_scale, const RECT &work_area) {
    const uint8_t *raw = nullptr;
    size_t sz = 0;
    if (!get_embedded_rcdata(IDR_LOGO_PNG, &raw, &sz)) return;
    int src_w = 0, src_h = 0, comp = 0;
    stbi_uc *src = stbi_load_from_memory(raw, static_cast<int>(sz), &src_w, &src_h, &comp, 4);
    if (!src || src_w <= 0 || src_h <= 0) {
        if (src) stbi_image_free(src);
        return;
    }

    int dst_w = std::max(1, static_cast<int>(roundf(640.0f * dpi_scale)));
    int dst_h = std::max(1, static_cast<int>(roundf(static_cast<float>(dst_w) * static_cast<float>(src_h) / static_cast<float>(src_w))));

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = dst_w;
    bmi.bmiHeader.biHeight = -dst_h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *dib_bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP hbmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    if (!hbmp || !dib_bits) {
        if (hbmp) DeleteObject(hbmp);
        if (mem_dc) DeleteDC(mem_dc);
        if (screen_dc) ReleaseDC(nullptr, screen_dc);
        stbi_image_free(src);
        return;
    }

    uint8_t *dst = static_cast<uint8_t *>(dib_bits);
    float sx_ratio = static_cast<float>(src_w) / static_cast<float>(dst_w);
    float sy_ratio = static_cast<float>(src_h) / static_cast<float>(dst_h);

    for (int y = 0; y < dst_h; y++) {
        float y0 = static_cast<float>(y) * sy_ratio;
        float y1 = static_cast<float>(y + 1) * sy_ratio;
        int iy0 = std::max(0, static_cast<int>(floorf(y0)));
        int iy1 = std::min(src_h - 1, static_cast<int>(ceilf(y1)) - 1);
        if (iy1 < iy0) iy1 = iy0;

        for (int x = 0; x < dst_w; x++) {
            float x0 = static_cast<float>(x) * sx_ratio;
            float x1 = static_cast<float>(x + 1) * sx_ratio;
            int ix0 = std::max(0, static_cast<int>(floorf(x0)));
            int ix1 = std::min(src_w - 1, static_cast<int>(ceilf(x1)) - 1);
            if (ix1 < ix0) ix1 = ix0;

            float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_a = 0.0f, sum_w = 0.0f;
            for (int sy = iy0; sy <= iy1; sy++) {
                float wy = std::min(y1, static_cast<float>(sy + 1)) - std::max(y0, static_cast<float>(sy));
                if (wy <= 0.0f) wy = 1.0f;
                const uint8_t *row = src + static_cast<size_t>(sy * src_w * 4);
                for (int sx = ix0; sx <= ix1; sx++) {
                    float wx = std::min(x1, static_cast<float>(sx + 1)) - std::max(x0, static_cast<float>(sx));
                    if (wx <= 0.0f) wx = 1.0f;
                    float w = wx * wy;
                    const uint8_t *p = row + static_cast<size_t>(sx * 4);
                    float a = static_cast<float>(p[3]) * (1.0f / 255.0f);
                    sum_r += static_cast<float>(p[0]) * a * w;
                    sum_g += static_cast<float>(p[1]) * a * w;
                    sum_b += static_cast<float>(p[2]) * a * w;
                    sum_a += static_cast<float>(p[3]) * w;
                    sum_w += w;
                }
            }

            float inv = (sum_w > 0.0f) ? (1.0f / sum_w) : 0.0f;
            uint8_t out_a = static_cast<uint8_t>(clamp_f(sum_a * inv + 0.5f, 0.0f, 255.0f));
            uint8_t out_r = static_cast<uint8_t>(clamp_f(sum_r * inv + 0.5f, 0.0f, static_cast<float>(out_a)));
            uint8_t out_g = static_cast<uint8_t>(clamp_f(sum_g * inv + 0.5f, 0.0f, static_cast<float>(out_a)));
            uint8_t out_b = static_cast<uint8_t>(clamp_f(sum_b * inv + 0.5f, 0.0f, static_cast<float>(out_a)));
            size_t di = static_cast<size_t>((y * dst_w + x) * 4);
            dst[di + 0] = out_b;
            dst[di + 1] = out_g;
            dst[di + 2] = out_r;
            dst[di + 3] = out_a;
        }
    }
    stbi_image_free(src);

    WNDCLASSEXW swc{};
    swc.cbSize = sizeof(swc);
    swc.lpfnWndProc = splash_wnd_proc;
    swc.hInstance = hInstance;
    swc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    swc.lpszClassName = L"SH3DE_Splash_WndClass";
    RegisterClassExW(&swc);

    int sx = work_area.left + ((work_area.right - work_area.left) - dst_w) / 2;
    int sy = work_area.top + ((work_area.bottom - work_area.top) - dst_h) / 2;

    HWND shwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        swc.lpszClassName, L"",
        WS_POPUP,
        sx, sy, dst_w, dst_h,
        nullptr, nullptr, hInstance, nullptr);

    if (shwnd) {
        HGDIOBJ old_bmp = SelectObject(mem_dc, hbmp);
        POINT pt_dst{ sx, sy };
        POINT pt_src{ 0, 0 };
        SIZE sz_wnd{ dst_w, dst_h };
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(shwnd, screen_dc, &pt_dst, &sz_wnd, mem_dc, &pt_src, 0, &blend, ULW_ALPHA);
        ShowWindow(shwnd, SW_SHOW);

        double t0 = now_seconds();
        MSG msg{};
        while (now_seconds() - t0 < 1.45) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (GetWindowLongPtrW(shwnd, GWLP_USERDATA) != 0) break;
            Sleep(10);
        }

        SelectObject(mem_dc, old_bmp);
        DestroyWindow(shwnd);
    }

    UnregisterClassW(swc.lpszClassName, hInstance);
    DeleteObject(hbmp);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
}

static void refresh_validation_if_needed() {
    std::string cur(g_app.path_utf8);
    if (cur != g_app.last_validated_path) {
        g_app.last_validated_path = cur;
        g_app.validation = validate_sh3_directory(utf8_to_wide(cur));
    }
}

static void render_state_setup(ImDrawList *dl, float alpha, float dt) {
    float s = g_app.dpi_scale;
    refresh_validation_if_needed();

    draw_tracked_text(dl, g_app.font_sans_sm, 11.0f * s,
                      ImVec2(48.0f * s, 168.0f * s),
                      rgba_u32(158, 138, 126, 0.84f * alpha),
                      "SILENT HILL 3 (2003 PC) DIRECTORY", 1.25f * s);

    ImGui::SetCursorScreenPos(ImVec2(48.0f * s, 190.0f * s));
    ImGui::PushFont(g_app.font_sans);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.06f, 0.04f, 0.03f, 0.44f * alpha));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.09f, 0.05f, 0.04f, 0.58f * alpha));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.11f, 0.06f, 0.04f, 0.70f * alpha));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.93f, 0.89f, 0.84f, alpha));
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, ImVec4(0.80f, 0.30f, 0.14f, 0.48f * alpha));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, 6.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 1.5f * s);
    ImGui::SetNextItemWidth(338.0f * s);
    ImGui::InputTextWithHint("##sh3_dir", "F:\\Games\\Silent Hill 3", g_app.path_utf8, sizeof(g_app.path_utf8));
    bool input_active = ImGui::IsItemActive();
    bool input_hovered = ImGui::IsItemHovered();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(5);
    ImGui::PopFont();

    ImU32 line_col = input_active
        ? rgba_u32(236, 108, 48, 0.92f * alpha)
        : (input_hovered ? rgba_u32(204, 148, 114, 0.55f * alpha)
                         : rgba_u32(170, 134, 112, 0.32f * alpha));
    dl->AddLine(ImVec2(48.0f * s, 219.0f * s), ImVec2(386.0f * s, 219.0f * s), line_col, 1.2f * s);

    if (draw_text_button(dl, "##browse_btn", "Browse...", g_app.font_sans_bold, 14.5f,
                         398.0f, 195.0f,
                         ImVec4(0.86f, 0.45f, 0.25f, 0.94f),
                         ImVec4(1.00f, 0.65f, 0.36f, 1.00f),
                         true, g_app.hover_browse, alpha, dt)) {
        std::wstring chosen;
        if (browse_for_folder(g_app.hwnd, utf8_to_wide(g_app.path_utf8), chosen)) {
            std::string u8 = wide_to_utf8(chosen);
            snprintf(g_app.path_utf8, sizeof(g_app.path_utf8), "%s", u8.c_str());
            g_app.last_validated_path.clear();
            g_app.setup_notice.clear();
            refresh_validation_if_needed();
        }
    }

    float dot_x = 53.0f * s;
    float dot_y = 240.0f * s;
    ImU32 dot_col = g_app.validation.valid
        ? rgba_u32(82, 206, 116, alpha)
        : (g_app.validation.kind == VAL_EMPTY ? rgba_u32(218, 146, 72, alpha)
                                              : rgba_u32(218, 76, 56, alpha));
    draw_glow(dl, dot_x, dot_y, 9.0f * s, 9.0f * s, (dot_col & 0x00FFFFFFu) | (static_cast<ImU32>(alpha * 95.0f) << 24));
    dl->AddCircleFilled(ImVec2(dot_x, dot_y), 3.6f * s, dot_col, 14);

    ImU32 status_txt_col = g_app.validation.valid
        ? rgba_u32(158, 214, 168, 0.94f * alpha)
        : (g_app.validation.kind == VAL_EMPTY ? rgba_u32(188, 168, 152, 0.85f * alpha)
                                              : rgba_u32(236, 128, 108, 0.94f * alpha));
    dl->AddText(g_app.font_sans, 14.0f * s, ImVec2(66.0f * s, 232.0f * s), status_txt_col, g_app.validation.message.c_str());

    draw_sh3_checkbox(dl, "##cb_shortcut", "Create Desktop Shortcut", 48.0f, 282.0f,
                      g_app.opt_desktop_shortcut, g_app.hover_cb_shortcut, alpha, dt);
    draw_sh3_checkbox(dl, "##cb_keep", "Keep original sh3.exe untouched", 48.0f, 314.0f,
                      g_app.opt_keep_original, g_app.hover_cb_keep, alpha, dt);

    const char *desc = g_app.opt_keep_original
        ? "Patches your local sh3.exe into SH3_Definitive.exe (DX12 + HD UI)."
        : "Backs up sh3.exe to sh3_orig.exe and installs as sh3.exe (Medal.tv compatible).";
    dl->AddText(g_app.font_sans, 13.5f * s, ImVec2(48.0f * s, 362.0f * s),
                rgba_u32(142, 124, 114, 0.86f * alpha), desc);

    if (!g_app.setup_notice.empty()) {
        ImU32 ncol = g_app.setup_notice_error
            ? rgba_u32(238, 110, 88, 0.95f * alpha)
            : rgba_u32(226, 168, 104, 0.92f * alpha);
        dl->AddText(g_app.font_sans, 13.5f * s, ImVec2(48.0f * s, 392.0f * s), ncol, g_app.setup_notice.c_str());
    }

#ifndef SH3DE_UNINSTALLER_ONLY
    if (draw_primary_button(dl, "##install_btn", "INSTALL", 48.0f, 434.0f, 154.0f, 40.0f,
                            g_app.validation.valid, g_app.hover_install, alpha, dt)) {
        start_install_worker();
    }
#endif

    if (draw_text_button(dl, "##cancel_setup", "Cancel", g_app.font_serif_btn, 17.5f,
                         230.0f, 443.0f,
                         ImVec4(0.66f, 0.59f, 0.54f, 0.85f),
                         ImVec4(0.96f, 0.90f, 0.84f, 1.00f),
                         true, g_app.hover_cancel, alpha, dt)) {
        g_app.should_close = true;
    }
}

static void render_state_installing(ImDrawList *dl, float alpha, float dt, double now_sec) {
    float s = g_app.dpi_scale;

    int outcome = g_app.worker_outcome.load();
    if (outcome != 0 && !g_app.worker_running.load()) {
        if (g_app.worker_thread.joinable()) g_app.worker_thread.join();
        if (g_app.pending_close_after_cancel) {
            g_app.should_close = true;
            return;
        }
        if (outcome == 1) {
            g_app.state = STATE_COMPLETE;
            g_app.state_fade = 0.0f;
            return;
        }
        std::lock_guard<std::mutex> lk(g_app.status_mtx);
        if (outcome == 2) {
            g_app.setup_notice = "Installation cancelled - original files were not modified.";
            g_app.setup_notice_error = false;
        } else {
            g_app.setup_notice = g_app.worker_error.empty() ? "Installation failed." : g_app.worker_error;
            g_app.setup_notice_error = true;
        }
        g_app.state = STATE_SETUP;
        g_app.state_fade = 0.0f;
        return;
    }

    float target_p = g_app.worker_progress.load();
    g_app.smooth_progress += (target_p - g_app.smooth_progress) * clamp_f(dt * 8.5f, 0.0f, 1.0f);
    if (target_p >= 1.0f) g_app.smooth_progress = 1.0f;

    std::string step_label;
    std::string detail;
    {
        std::lock_guard<std::mutex> lk(g_app.status_mtx);
        step_label = g_app.live_step_label;
        detail = g_app.live_detail;
    }
    int cur_step = g_app.worker_step.load();

    dl->AddText(g_app.font_serif_lg, 25.0f * s, ImVec2(48.0f * s, 174.0f * s),
                rgba_u32(242, 233, 224, alpha), "Installing Definitive Edition...");

    dl->AddText(g_app.font_sans, 14.5f * s, ImVec2(48.0f * s, 212.0f * s),
                rgba_u32(188, 168, 154, 0.92f * alpha), step_label.c_str());

    char pct_buf[16] = {};
    snprintf(pct_buf, sizeof(pct_buf), "%d%%", static_cast<int>(clamp_f(g_app.smooth_progress * 100.0f, 0.0f, 100.0f) + 0.5f));
    ImVec2 pct_sz = g_app.font_sans_bold->CalcTextSizeA(15.0f * s, FLT_MAX, 0.0f, pct_buf);
    dl->AddText(g_app.font_sans_bold, 15.0f * s, ImVec2(468.0f * s - pct_sz.x, 211.0f * s),
                rgba_u32(242, 228, 214, 0.95f * alpha), pct_buf);

    draw_chevron_progress(dl, 48.0f, 240.0f, 420.0f, 20.0f, g_app.smooth_progress, alpha, now_sec, true);

    int secs = std::max(0, static_cast<int>(now_sec - g_app.install_start_sec));
    char elap_buf[256] = {};
    snprintf(elap_buf, sizeof(elap_buf), "Elapsed: %02d:%02d   -   %s", secs / 60, secs % 60, detail.c_str());
    dl->AddText(g_app.font_sans, 13.0f * s, ImVec2(48.0f * s, 270.0f * s),
                rgba_u32(150, 132, 120, 0.88f * alpha), elap_buf);

    static const char *kStepsActive[5] = {
        "Verifying Silent Hill 3 installation...",
        "Patching game executable...",
        "Extracting HD UI & Splash Assets...",
        "Installing DirectX 12 & Upscaling Libraries...",
        "Creating Shortcuts...",
    };
    static const char *kStepsDone[5] = {
        "Verified Silent Hill 3 PC files",
        "Patched game executable via xdelta3",
        "Extracted HD UI & splash assets",
        "Installed DirectX 12 & upscaling libraries",
        "Created shortcuts & uninstall manifest",
    };

    float y0 = 304.0f;
    for (int i = 0; i < 5; i++) {
        float row_y = y0 + static_cast<float>(i) * 24.0f;
        float icon_x = 54.0f * s;
        float icon_y = (row_y + 7.5f) * s;
        if (i < cur_step) {
            draw_checkmark(dl, icon_x, icon_y, 9.5f * s, rgba_u32(92, 206, 122, 0.92f * alpha));
            dl->AddText(g_app.font_sans, 13.5f * s, ImVec2(70.0f * s, row_y * s),
                        rgba_u32(162, 186, 158, 0.86f * alpha), kStepsDone[i]);
        } else if (i == cur_step) {
            float pulse = 0.55f + 0.45f * sinf(static_cast<float>(now_sec) * 6.0f);
            draw_glow(dl, icon_x, icon_y, 10.0f * s, 10.0f * s, rgba_u32(246, 128, 56, alpha * 0.45f * pulse));
            dl->AddCircleFilled(ImVec2(icon_x, icon_y), 3.4f * s, rgba_u32(252, 138, 66, alpha), 14);
            dl->AddText(g_app.font_sans, 13.5f * s, ImVec2(70.0f * s, row_y * s),
                        rgba_u32(236, 208, 184, 0.96f * alpha), kStepsActive[i]);
        } else {
            dl->AddCircleFilled(ImVec2(icon_x, icon_y), 2.4f * s, rgba_u32(146, 128, 118, 0.28f * alpha), 10);
            dl->AddText(g_app.font_sans, 13.5f * s, ImVec2(70.0f * s, row_y * s),
                        rgba_u32(138, 122, 112, 0.48f * alpha), kStepsActive[i]);
        }
    }

    bool cancelling = g_app.cancel_requested.load();
    if (draw_text_button(dl, "##cancel_inst", cancelling ? "Cancelling..." : "Cancel",
                         g_app.font_serif_btn, 17.5f, 48.0f, 452.0f,
                         ImVec4(0.68f, 0.60f, 0.55f, 0.88f),
                         ImVec4(0.98f, 0.88f, 0.80f, 1.00f),
                         !cancelling, g_app.hover_cancel, alpha, dt)) {
        request_cancel_install();
    }
}

static void render_state_complete(ImDrawList *dl, float alpha, float dt, double now_sec) {
    float s = g_app.dpi_scale;

    draw_glow(dl, 58.0f * s, 192.0f * s, 18.0f * s, 18.0f * s, rgba_u32(82, 206, 116, 0.28f * alpha));
    dl->AddCircle(ImVec2(58.0f * s, 192.0f * s), 11.0f * s, rgba_u32(92, 210, 126, 0.88f * alpha), 24, 1.5f * s);
    draw_checkmark(dl, 58.0f * s, 192.0f * s, 11.0f * s, rgba_u32(118, 232, 146, alpha));

    dl->AddText(g_app.font_serif_lg, 24.0f * s, ImVec2(80.0f * s, 179.0f * s),
                rgba_u32(246, 238, 228, alpha), "Silent Hill 3: Definitive Edition is ready.");

    draw_chevron_progress(dl, 48.0f, 224.0f, 420.0f, 18.0f, 1.0f, alpha * 0.92f, now_sec, false);

    std::wstring dir;
    std::wstring exe;
    bool replaced = false;
    bool dsk = false;
    {
        std::lock_guard<std::mutex> lk(g_app.status_mtx);
        dir = g_app.installed_dir;
        exe = g_app.installed_launch_exe;
        replaced = g_app.installed_replaced_sh3;
        dsk = g_app.installed_desktop_lnk;
    }

    std::string dir_u8 = wide_to_utf8(dir);
    dl->AddText(g_app.font_sans_sm, 11.0f * s, ImVec2(48.0f * s, 266.0f * s),
                rgba_u32(154, 134, 122, 0.82f * alpha), "INSTALLED LOCATION");
    dl->AddText(g_app.font_sans, 14.5f * s, ImVec2(48.0f * s, 284.0f * s),
                rgba_u32(228, 216, 204, 0.95f * alpha), dir_u8.c_str());

    const char *note1 = replaced
        ? "Original sh3.exe was backed up safely as sh3_orig.exe."
        : "Original sh3.exe, data and savedata remain completely untouched.";
    dl->AddText(g_app.font_sans, 13.8f * s, ImVec2(48.0f * s, 326.0f * s),
                rgba_u32(170, 152, 140, 0.88f * alpha), note1);

    const char *note2 = dsk
        ? "Desktop shortcut and Uninstall_SH3DE.lnk have been created."
        : "Uninstall_SH3DE.lnk has been created in your game directory.";
    dl->AddText(g_app.font_sans, 13.8f * s, ImVec2(48.0f * s, 350.0f * s),
                rgba_u32(152, 136, 126, 0.82f * alpha), note2);

    if (draw_primary_button(dl, "##launch_btn", "LAUNCH GAME", 48.0f, 434.0f, 198.0f, 40.0f,
                            true, g_app.hover_launch, alpha, dt)) {
        if (!exe.empty()) {
            ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
        }
        g_app.should_close = true;
    }

    if (draw_text_button(dl, "##close_done", "CLOSE", g_app.font_serif_btn, 17.5f,
                         276.0f, 443.0f,
                         ImVec4(0.68f, 0.60f, 0.55f, 0.88f),
                         ImVec4(0.98f, 0.90f, 0.84f, 1.00f),
                         true, g_app.hover_close_btn, alpha, dt)) {
        g_app.should_close = true;
    }
}

static void render_state_uninstall(ImDrawList *dl, float alpha, float dt) {
    float s = g_app.dpi_scale;

    dl->AddText(g_app.font_serif_lg, 24.5f * s, ImVec2(48.0f * s, 176.0f * s),
                rgba_u32(244, 234, 224, alpha), "Uninstall Definitive Edition");

    draw_tracked_text(dl, g_app.font_sans_sm, 11.0f * s,
                      ImVec2(48.0f * s, 222.0f * s),
                      rgba_u32(158, 138, 126, 0.84f * alpha),
                      "TARGET INSTALLATION DIRECTORY", 1.25f * s);

    ImGui::SetCursorScreenPos(ImVec2(48.0f * s, 242.0f * s));
    ImGui::PushFont(g_app.font_sans);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.06f, 0.04f, 0.03f, 0.44f * alpha));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.09f, 0.05f, 0.04f, 0.58f * alpha));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.11f, 0.06f, 0.04f, 0.70f * alpha));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.93f, 0.89f, 0.84f, alpha));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, 6.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::SetNextItemWidth(338.0f * s);
    ImGui::InputText("##uninst_dir", g_app.path_utf8, sizeof(g_app.path_utf8));
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    ImGui::PopFont();
    dl->AddLine(ImVec2(48.0f * s, 271.0f * s), ImVec2(386.0f * s, 271.0f * s),
                rgba_u32(170, 134, 112, 0.36f * alpha), 1.2f * s);

    if (draw_text_button(dl, "##browse_uninst", "Browse...", g_app.font_sans_bold, 14.5f,
                         398.0f, 247.0f,
                         ImVec4(0.86f, 0.45f, 0.25f, 0.94f),
                         ImVec4(1.00f, 0.65f, 0.36f, 1.00f),
                         true, g_app.hover_browse, alpha, dt)) {
        std::wstring chosen;
        if (browse_for_folder(g_app.hwnd, utf8_to_wide(g_app.path_utf8), chosen)) {
            std::string u8 = wide_to_utf8(chosen);
            snprintf(g_app.path_utf8, sizeof(g_app.path_utf8), "%s", u8.c_str());
        }
    }

    dl->AddText(g_app.font_sans, 14.0f * s, ImVec2(48.0f * s, 304.0f * s),
                rgba_u32(188, 170, 158, 0.90f * alpha),
                "Removes only Silent Hill 3: Definitive Edition files and shortcuts.");
    dl->AddText(g_app.font_sans, 13.8f * s, ImVec2(48.0f * s, 328.0f * s),
                rgba_u32(154, 186, 152, 0.86f * alpha),
                "Your original sh3.exe, data folder, and savedata will never be deleted.");

    bool has_dir = dir_exists_w(utf8_to_wide(g_app.path_utf8));
    if (draw_primary_button(dl, "##uninst_go", "UNINSTALL", 48.0f, 434.0f, 174.0f, 40.0f,
                            has_dir, g_app.hover_install, alpha, dt)) {
        g_app.uninstall_dir = utf8_to_wide(g_app.path_utf8);
        g_app.uninstall_ok = perform_uninstall(g_app.uninstall_dir, g_app.uninstall_summary, g_app.schedule_self_delete);
        g_app.state = STATE_UNINSTALL_DONE;
        g_app.state_fade = 0.0f;
    }

    if (draw_text_button(dl, "##cancel_uninst", "Cancel", g_app.font_serif_btn, 17.5f,
                         250.0f, 443.0f,
                         ImVec4(0.68f, 0.60f, 0.55f, 0.88f),
                         ImVec4(0.98f, 0.90f, 0.84f, 1.00f),
                         true, g_app.hover_cancel, alpha, dt)) {
        g_app.should_close = true;
    }
}

static void render_state_uninstall_done(ImDrawList *dl, float alpha, float dt) {
    float s = g_app.dpi_scale;
    const char *title = g_app.uninstall_ok ? "Definitive Edition has been removed." : "Uninstall could not complete.";
    dl->AddText(g_app.font_serif_lg, 24.0f * s, ImVec2(48.0f * s, 184.0f * s),
                rgba_u32(244, 234, 224, alpha), title);
    dl->AddText(g_app.font_sans, 14.2f * s, ImVec2(48.0f * s, 234.0f * s),
                rgba_u32(182, 166, 156, 0.92f * alpha), g_app.uninstall_summary.c_str());

    if (draw_primary_button(dl, "##close_uninst", "CLOSE", 48.0f, 434.0f, 140.0f, 40.0f,
                            true, g_app.hover_close_btn, alpha, dt)) {
        g_app.should_close = true;
    }
}

static bool create_d3d11(HWND hwnd, int w, int h) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = static_cast<UINT>(w);
    sd.BufferDesc.Height = static_cast<UINT>(h);
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL out_lvl{};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        levels, 2, D3D11_SDK_VERSION,
        &sd, &g_app.swapchain, &g_app.device, &out_lvl, &g_app.ctx);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            levels, 2, D3D11_SDK_VERSION,
            &sd, &g_app.swapchain, &g_app.device, &out_lvl, &g_app.ctx);
    }
    if (FAILED(hr)) return false;

    ID3D11Texture2D *bb = nullptr;
    if (FAILED(g_app.swapchain->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
    hr = g_app.device->CreateRenderTargetView(bb, nullptr, &g_app.rtv);
    bb->Release();
    return SUCCEEDED(hr);
}

static void cleanup_d3d11() {
    g_app.tex_bg.release();
    g_app.tex_logo.release();
    g_app.tex_glow.release();
    if (g_app.rtv) { g_app.rtv->Release(); g_app.rtv = nullptr; }
    if (g_app.swapchain) { g_app.swapchain->Release(); g_app.swapchain = nullptr; }
    if (g_app.ctx) { g_app.ctx->Release(); g_app.ctx = nullptr; }
    if (g_app.device) { g_app.device->Release(); g_app.device = nullptr; }
}

static ImFont *load_font_candidates(ImGuiIO &io, const char *const *paths, int count, float px_size) {
    ImFontConfig cfg;
    cfg.OversampleH = 3;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;
    for (int i = 0; i < count; i++) {
        if (GetFileAttributesA(paths[i]) != INVALID_FILE_ATTRIBUTES) {
            ImFont *f = io.Fonts->AddFontFromFileTTF(paths[i], px_size, &cfg);
            if (f) return f;
        }
    }
    return io.Fonts->AddFontDefault();
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    switch (msg) {
        case WM_NCHITTEST: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(hwnd, &pt);
            float lx = static_cast<float>(pt.x) / g_app.dpi_scale;
            float ly = static_cast<float>(pt.y) / g_app.dpi_scale;
            if (ly <= 44.0f && lx < 872.0f) return HTCAPTION;
            if (!g_app.intro_active && lx >= 520.0f && ly > 44.0f) return HTCAPTION;
            return HTCLIENT;
        }
        case WM_CLOSE:
            if (g_app.worker_running.load()) {
                request_cancel_install();
                g_app.pending_close_after_cancel = true;
                return 0;
            }
            g_app.should_close = true;
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void enable_dpi_awareness() {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        using SetDpiCtxFn = BOOL(WINAPI *)(DPI_AWARENESS_CONTEXT);
        auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(u32, "SetProcessDpiAwarenessContext"));
        if (fn) {
            fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            return;
        }
    }
    SetProcessDPIAware();
}

static float query_system_dpi_scale() {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        using GetDpiSysFn = UINT(WINAPI *)(void);
        auto fn = reinterpret_cast<GetDpiSysFn>(GetProcAddress(u32, "GetDpiForSystem"));
        if (fn) {
            UINT d = fn();
            if (d >= 96) return static_cast<float>(d) / 96.0f;
        }
    }
    HDC hdc = GetDC(nullptr);
    int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    return std::max(1.0f, static_cast<float>(dpi) / 96.0f);
}

}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    enable_dpi_awareness();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    g_app.hinst = hInstance;

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool cli_uninstall_ui = false;
    bool cli_uninstall_silent = false;
    bool cli_auto_install = false;
    bool cli_no_shortcut = false;
    bool cli_replace_sh3 = false;
    bool cli_skip_intro = false;
    std::wstring cli_target_dir;

#ifdef SH3DE_UNINSTALLER_ONLY
    cli_uninstall_ui = true;
    cli_skip_intro = true;
#endif

    for (int i = 1; i < argc; i++) {
        std::wstring a = to_lower_w(argv[i]);
        if (a == L"--uninstall") {
            cli_uninstall_ui = true;
            cli_skip_intro = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') cli_target_dir = trim_path(argv[++i]);
        } else if (a == L"--uninstall-silent") {
            cli_uninstall_silent = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') cli_target_dir = trim_path(argv[++i]);
        } else if (a == L"--auto-install") {
            cli_auto_install = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') cli_target_dir = trim_path(argv[++i]);
        } else if (a == L"--no-shortcut") {
            cli_no_shortcut = true;
        } else if (a == L"--replace-sh3") {
            cli_replace_sh3 = true;
        } else if (a == L"--skip-intro") {
            cli_skip_intro = true;
        } else if (argv[i][0] != L'-' && cli_target_dir.empty()) {
            cli_target_dir = trim_path(argv[i]);
        }
    }
    if (argv) LocalFree(argv);

    if (cli_uninstall_silent) {
        std::string summary;
        bool self_del = false;
        bool ok = perform_uninstall(cli_target_dir, summary, self_del);
        CoUninitialize();
        if (self_del) launch_self_delete();
        return ok ? 0 : 1;
    }

#ifndef SH3DE_UNINSTALLER_ONLY
    if (cli_auto_install) {
        bool ok = execute_install_pipeline(cli_target_dir, !cli_no_shortcut, !cli_replace_sh3);
        CoUninitialize();
        return ok ? 0 : 1;
    }
#endif

    if (cli_uninstall_ui) {
        g_app.state = STATE_UNINSTALL;
        g_app.intro_active = false;
        if (cli_target_dir.empty()) {
            wchar_t self_buf[MAX_PATH] = {};
            if (GetModuleFileNameW(nullptr, self_buf, MAX_PATH) > 0) {
                cli_target_dir = std::filesystem::path(self_buf).parent_path().wstring();
            }
        }
        std::string u8 = wide_to_utf8(cli_target_dir);
        snprintf(g_app.path_utf8, sizeof(g_app.path_utf8), "%s", u8.c_str());
    } else {
        g_app.state = STATE_SETUP;
        g_app.intro_active = !cli_skip_intro;
        std::wstring initial = cli_target_dir.empty() ? detect_default_sh3_dir() : cli_target_dir;
        std::string u8 = wide_to_utf8(initial);
        snprintf(g_app.path_utf8, sizeof(g_app.path_utf8), "%s", u8.c_str());
        refresh_validation_if_needed();
    }

    g_app.dpi_scale = query_system_dpi_scale();
    int win_w = static_cast<int>(roundf(kLogicalW * g_app.dpi_scale));
    int win_h = static_cast<int>(roundf(kLogicalH * g_app.dpi_scale));

    HMONITOR mon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    if (!cli_uninstall_ui && !cli_skip_intro) {
        show_transparent_logo_splash(hInstance, g_app.dpi_scale, mi.rcWork);
    }
    g_app.intro_active = false;
    g_app.state_fade = 1.0f;

    int wx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - win_w) / 2;
    int wy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - win_h) / 2;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.lpszClassName = L"SH3DE_Setup_WndClass";
    RegisterClassExW(&wc);

    const wchar_t *win_title = cli_uninstall_ui
        ? L"Silent Hill 3: Definitive Edition — Uninstall"
        : L"Silent Hill 3: Definitive Edition — Setup";

    g_app.hwnd = CreateWindowExW(
        0, wc.lpszClassName, win_title,
        WS_POPUP | WS_MINIMIZEBOX,
        wx, wy, win_w, win_h,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_app.hwnd) {
        CoUninitialize();
        return 1;
    }

    DWORD corner_pref = 1;
    DwmSetWindowAttribute(g_app.hwnd, 33, &corner_pref, sizeof(corner_pref));
    COLORREF border_col = RGB(42, 26, 20);
    DwmSetWindowAttribute(g_app.hwnd, 34, &border_col, sizeof(border_col));

    if (!create_d3d11(g_app.hwnd, win_w, win_h)) {
        DestroyWindow(g_app.hwnd);
        CoUninitialize();
        return 1;
    }

    load_texture_from_rcdata(IDR_BG_JPG, g_app.tex_bg);
    load_texture_from_rcdata(IDR_LOGO_PNG, g_app.tex_logo);
    create_glow_texture(g_app.tex_glow);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    ImGui::StyleColorsDark();

    float s = g_app.dpi_scale;
    const char *serif_paths[] = {
        "C:\\Windows\\Fonts\\times.ttf",
        "C:\\Windows\\Fonts\\georgia.ttf",
        "C:\\Windows\\Fonts\\pala.ttf",
        "C:\\Windows\\Fonts\\constan.ttf",
    };
    const char *sans_paths[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf",
    };
    const char *sans_bold_paths[] = {
        "C:\\Windows\\Fonts\\seguisb.ttf",
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arialbd.ttf",
    };

    g_app.font_sans = load_font_candidates(io, sans_paths, 2, 14.5f * s);
    g_app.font_sans_sm = load_font_candidates(io, sans_paths, 2, 11.5f * s);
    g_app.font_sans_bold = load_font_candidates(io, sans_bold_paths, 3, 15.0f * s);
    g_app.font_serif_lg = load_font_candidates(io, serif_paths, 4, 25.0f * s);
    g_app.font_serif_btn = load_font_candidates(io, serif_paths, 4, 19.5f * s);

    ImGui_ImplWin32_Init(g_app.hwnd);
    ImGui_ImplDX11_Init(g_app.device, g_app.ctx);

    g_app.app_start_sec = now_seconds();
    g_app.intro_start_sec = g_app.app_start_sec;
    g_app.last_frame_sec = g_app.app_start_sec;
    bool window_shown = false;

    MSG msg{};
    while (!g_app.should_close) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_app.should_close = true;
        }
        if (g_app.should_close) break;

        double now_sec = now_seconds();
        float dt = clamp_f(static_cast<float>(now_sec - g_app.last_frame_sec), 0.0005f, 0.1f);
        g_app.last_frame_sec = now_sec;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(static_cast<float>(win_w), static_cast<float>(win_h)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.015f, 0.015f, 1.0f));
        ImGui::Begin("##sh3de_root", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        ImDrawList *dl = ImGui::GetWindowDrawList();

        draw_card_background(dl, 1.0f);
        g_app.state_fade = clamp_f(g_app.state_fade + dt * 3.8f, 0.0f, 1.0f);
        float ui_alpha = ease_out_cubic(g_app.state_fade);

        switch (g_app.state) {
            case STATE_SETUP:
                render_state_setup(dl, ui_alpha, dt);
                break;
            case STATE_INSTALLING:
                render_state_installing(dl, ui_alpha, dt, now_sec);
                break;
            case STATE_COMPLETE:
                render_state_complete(dl, ui_alpha, dt, now_sec);
                break;
            case STATE_UNINSTALL:
                render_state_uninstall(dl, ui_alpha, dt);
                break;
            case STATE_UNINSTALL_DONE:
                render_state_uninstall_done(dl, ui_alpha, dt);
                break;
        }

        draw_window_chrome(dl, 1.0f, dt);

        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);

        ImGui::Render();
        const float clear_col[4] = { 0.02f, 0.015f, 0.015f, 1.0f };
        g_app.ctx->OMSetRenderTargets(1, &g_app.rtv, nullptr);
        g_app.ctx->ClearRenderTargetView(g_app.rtv, clear_col);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_app.swapchain->Present(1, 0);
        if (!window_shown) {
            ShowWindow(g_app.hwnd, SW_SHOW);
            SetForegroundWindow(g_app.hwnd);
            window_shown = true;
        }
    }

    if (g_app.worker_running.load()) {
        request_cancel_install();
    }
    if (g_app.worker_thread.joinable()) {
        g_app.worker_thread.join();
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanup_d3d11();
    DestroyWindow(g_app.hwnd);
    UnregisterClassW(wc.lpszClassName, hInstance);
    CoUninitialize();

    if (g_app.schedule_self_delete) {
        launch_self_delete();
    }
    return 0;
}
