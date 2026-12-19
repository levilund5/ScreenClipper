/*
 * Screen Replay Buffer Clipper (Native Windows C++17, Win32 + GDI/GDI+)
 *
 * Zero external dependencies — links only built-in Windows SDK libraries:
 *   gdi32, gdiplus, user32, comctl32, ole32, winmm
 *
 * Features:
 *   - Rolling JPEG-compressed frame buffer kept strictly in RAM (via GDI+ IStream)
 *   - Global hotkeys: Win+F10 captures a clip into memory; Ctrl+Z toggles menu
 *   - Scrollable clip duration control (0:30 to 5:00 in 15s steps)
 *   - In-memory clip list + built-in player (Play/Pause, Scrubber, Replay, Delete)
 *   - Live RAM & clip-count indicator + MessageBeep confirmation
 *
 * Note on macOS: If porting this project to macOS, use Command+F10 for clipping
 * and Command+Z for the menu (with Screen Recording & Accessibility permissions).
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <objidl.h>
#include <commctrl.h>
#include <ole2.h>

// GDI+ headers rely on unqualified min/max under some toolchains.
using std::max;
using std::min;
#include <gdiplus.h>

#include "clipper_core.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")
#endif

// =============================================================================
// CONFIGURATION (edit these lines to customize, then rebuild)
// =============================================================================

constexpr int   DEFAULT_CLIP_SECONDS = 120;     // Initial buffer length (30 to 300s)
constexpr int   CAPTURE_FPS          = 12;      // Frames per second (10-15 recommended)
constexpr int   MAX_WIDTH            = 960;     // Downscale width in px (0 = native)
constexpr ULONG JPEG_QUALITY         = 65;      // 1-100 JPEG quality (lower = less RAM)
constexpr bool  PLAY_SOUND           = true;    // MessageBeep on capture
constexpr bool  SHOW_TOAST           = true;    // Non-activating corner popup on capture
constexpr UINT  TOAST_DURATION_MS    = 2500;    // Auto-dismiss timeout (~2.5 seconds)
constexpr bool  START_MENU_HIDDEN    = false;   // true = start hidden until Ctrl+Z

// Clip hotkey (Windows RegisterHotKey): default Windows + F10
// macOS port equivalent: Command + F10
constexpr UINT CLIP_HOTKEY_MODS = MOD_WIN | MOD_NOREPEAT;
constexpr UINT CLIP_HOTKEY_VK   = VK_F10;

// Menu toggle hotkey (Windows RegisterHotKey): default Ctrl + Z
// WARNING: Ctrl+Z overlaps with Undo in almost every Windows app!
// Change to e.g. (MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'Z') or (MOD_NOREPEAT, VK_F9)
// macOS port equivalent: Command + Z
constexpr UINT MENU_HOTKEY_MODS = MOD_CONTROL | MOD_NOREPEAT;
constexpr UINT MENU_HOTKEY_VK   = 'Z';

// =============================================================================
// END CONFIGURATION
// =============================================================================

namespace {

enum ControlId : int {
    ID_HOTKEY_CLIP = 1,
    ID_HOTKEY_MENU = 2,

    ID_TIMER_PLAYBACK = 101,
    ID_TIMER_RAM      = 102,
    ID_TIMER_TOAST    = 103,

    ID_DURATION_SLIDER = 201,
    ID_DURATION_LABEL  = 202,
    ID_BTN_CAPTURE     = 203,
    ID_BTN_QUIT        = 204,
    ID_BTN_PAUSE       = 207,
    ID_STATUS_LABEL    = 205,
    ID_RAM_LABEL       = 206,

    ID_CLIP_LIST       = 301,
    ID_BTN_DELETE      = 302,

    ID_PLAYER_TITLE    = 401,
    ID_PLAYER_CANVAS   = 402,
    ID_BTN_PLAY        = 403,
    ID_BTN_REPLAY      = 404,
    ID_SCRUBBER        = 405,
    ID_TIME_LABEL      = 406,
};

// Global app state (GUI runs strictly on main thread; capture thread only writes to g_buffer)
clipper::ReplayBuffer g_buffer(DEFAULT_CLIP_SECONDS, CAPTURE_FPS);
clipper::ClipLibrary  g_clips;
std::atomic<bool>     g_stop{false};
std::atomic<bool>     g_capture_paused{false};
std::thread           g_capture_thread;
ULONG_PTR             g_gdiplus_token = 0;
CLSID                 g_jpeg_clsid{};
bool                  g_has_jpeg_clsid = false;

// Window / control handles
HWND g_hwnd_main        = nullptr;
HWND g_hwnd_dur_label   = nullptr;
HWND g_hwnd_dur_slider  = nullptr;
HWND g_hwnd_btn_pause   = nullptr;
HWND g_hwnd_btn_capture = nullptr;
HWND g_hwnd_btn_quit    = nullptr;
HWND g_hwnd_status      = nullptr;
HWND g_hwnd_ram         = nullptr;
HWND g_hwnd_list        = nullptr;
HWND g_hwnd_btn_delete  = nullptr;
HWND g_hwnd_player_title= nullptr;
HWND g_hwnd_canvas      = nullptr;
HWND g_hwnd_btn_play    = nullptr;
HWND g_hwnd_btn_replay  = nullptr;
HWND g_hwnd_scrubber    = nullptr;
HWND g_hwnd_time        = nullptr;
HWND g_hwnd_toast       = nullptr;
HFONT g_font            = nullptr;
HFONT g_font_bold       = nullptr;
HFONT g_toast_title_font = nullptr;
HFONT g_toast_sub_font   = nullptr;
std::wstring g_toast_title;
std::wstring g_toast_sub = L"Saved to menu  •  Ctrl+Z to view";

// Playback state (main thread only)
int  g_selected_index = -1;
int  g_play_index     = 0;
bool g_is_playing     = false;
bool g_scrub_updating = false;
bool g_menu_visible   = !START_MENU_HIDDEN;

std::wstring to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], needed);
    return out;
}

std::string now_time_string() {
    std::time_t t = std::time(nullptr);
    std::tm tm_buf{};
#ifdef _MSC_VER
    localtime_s(&tm_buf, &t);
#else
    tm_buf = *std::localtime(&t);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return std::string(buf);
}

bool get_encoder_clsid(const WCHAR* format, CLSID* out_clsid) {
    UINT num = 0;
    UINT size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return false;

    std::vector<uint8_t> buffer(size);
    auto* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    if (Gdiplus::GetImageEncoders(num, size, info) != Gdiplus::Ok) {
        return false;
    }
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(info[i].MimeType, format) == 0) {
            *out_clsid = info[i].Clsid;
            return true;
        }
    }
    return false;
}

std::vector<uint8_t> capture_screen_jpeg() {
    std::vector<uint8_t> result;
    if (!g_has_jpeg_clsid) return result;

    int src_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int src_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int src_w = GetSystemMetrics(SM_CXSCREEN);
    int src_h = GetSystemMetrics(SM_CYSCREEN);
    if (src_w <= 0 || src_h <= 0) return result;
    (void)src_x;
    (void)src_y;

    HDC hdc_screen = GetDC(nullptr);
    if (!hdc_screen) return result;
    HDC hdc_mem = CreateCompatibleDC(hdc_screen);
    HBITMAP hbmp = CreateCompatibleBitmap(hdc_screen, src_w, src_h);
    if (!hdc_mem || !hbmp) {
        if (hbmp) DeleteObject(hbmp);
        if (hdc_mem) DeleteDC(hdc_mem);
        ReleaseDC(nullptr, hdc_screen);
        return result;
    }

    HGDIOBJ old_obj = SelectObject(hdc_mem, hbmp);
    BitBlt(hdc_mem, 0, 0, src_w, src_h, hdc_screen, 0, 0, SRCCOPY | CAPTUREBLT);
    SelectObject(hdc_mem, old_obj);
    DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_screen);

    {
        Gdiplus::Bitmap src_bmp(hbmp, nullptr);
        clipper::Size dst = clipper::compute_scaled_size(src_w, src_h, MAX_WIDTH);

        Gdiplus::Bitmap scaled_bmp(dst.width, dst.height, PixelFormat24bppRGB);
        Gdiplus::Bitmap* target = &src_bmp;
        if (dst.width != src_w || dst.height != src_h) {
            Gdiplus::Graphics g(&scaled_bmp);
            g.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
            g.DrawImage(&src_bmp, 0, 0, dst.width, dst.height);
            target = &scaled_bmp;
        }

        IStream* stream = nullptr;
        if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
            Gdiplus::EncoderParameters params{};
            ULONG quality = JPEG_QUALITY;
            params.Count = 1;
            params.Parameter[0].Guid = Gdiplus::EncoderQuality;
            params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
            params.Parameter[0].NumberOfValues = 1;
            params.Parameter[0].Value = &quality;

            if (target->Save(stream, &g_jpeg_clsid, &params) == Gdiplus::Ok) {
                HGLOBAL hglobal = nullptr;
                if (SUCCEEDED(GetHGlobalFromStream(stream, &hglobal)) && hglobal) {
                    SIZE_T sz = GlobalSize(hglobal);
                    if (sz > 0) {
                        void* ptr = GlobalLock(hglobal);
                        if (ptr) {
                            result.assign(static_cast<uint8_t*>(ptr),
                                          static_cast<uint8_t*>(ptr) + sz);
                            GlobalUnlock(hglobal);
                        }
                    }
                }
            }
            stream->Release();
        }
    }

    DeleteObject(hbmp);
    return result;
}

void capture_loop() {
    const auto interval = std::chrono::microseconds(1000000 / (std::max)(1, CAPTURE_FPS));
    const auto start_tp = std::chrono::steady_clock::now();
    auto next_tp = start_tp;

    while (!g_stop.load()) {
        if (g_capture_paused.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            next_tp = std::chrono::steady_clock::now();
            continue;
        }

        auto now = std::chrono::steady_clock::now();
        if (now < next_tp) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        auto jpeg = capture_screen_jpeg();
        double ts = std::chrono::duration<double>(now - start_tp).count();
        if (!jpeg.empty()) {
            g_buffer.push(ts, std::move(jpeg));
        }

        next_tp += interval;
        auto after = std::chrono::steady_clock::now();
        if (next_tp < after) {
            next_tp = after + interval;
        }
    }
}

void update_ram_indicator() {
    auto st = g_buffer.stats();
    std::size_t clips_bytes = g_clips.total_bytes();
    std::size_t total_bytes = st.total_bytes + clips_bytes;

    std::string state = g_capture_paused.load() ? "Paused | " : "";
    std::string text = state + "Buffer: " + clipper::format_bytes(st.total_bytes)
                     + " | Clips: " + std::to_string(g_clips.count())
                     + " (" + clipper::format_bytes(clips_bytes) + ")"
                     + " | Total: " + clipper::format_bytes(total_bytes);
    SetWindowTextW(g_hwnd_ram, to_wide(text).c_str());
}

void set_status(const std::string& msg) {
    SetWindowTextW(g_hwnd_status, to_wide(msg).c_str());
}

void pause_playback() {
    g_is_playing = false;
    KillTimer(g_hwnd_main, ID_TIMER_PLAYBACK);
    SetWindowTextW(g_hwnd_btn_play, L"Play");
}

void update_time_label(const clipper::Clip* clip) {
    if (!clip || clip->frames.empty()) {
        SetWindowTextW(g_hwnd_time, L"0:00 / 0:00");
        return;
    }
    double cur_t = clip->fps > 0.0 ? static_cast<double>(g_play_index) / clip->fps : 0.0;
    std::string txt = clipper::format_duration(cur_t) + " / " + clipper::format_duration(clip->duration_s);
    SetWindowTextW(g_hwnd_time, to_wide(txt).c_str());
}

void render_canvas_frame(HDC hdc, const RECT& rc) {
    HBRUSH bg_brush = CreateSolidBrush(RGB(17, 18, 22));
    FillRect(hdc, &rc, bg_brush);
    DeleteObject(bg_brush);

    const clipper::Clip* clip = g_selected_index >= 0
        ? g_clips.get_clip(static_cast<std::size_t>(g_selected_index))
        : nullptr;
    if (!clip || clip->frames.empty()) {
        return;
    }

    int idx = (std::max)(0, (std::min)(static_cast<int>(clip->frames.size()) - 1, g_play_index));
    const auto& jpeg = clip->frames[static_cast<std::size_t>(idx)].jpeg;
    if (jpeg.empty()) return;

    HGLOBAL hglobal = GlobalAlloc(GMEM_MOVEABLE, jpeg.size());
    if (!hglobal) return;
    void* ptr = GlobalLock(hglobal);
    if (!ptr) {
        GlobalFree(hglobal);
        return;
    }
    memcpy(ptr, jpeg.data(), jpeg.size());
    GlobalUnlock(hglobal);

    IStream* stream = nullptr;
    if (SUCCEEDED(CreateStreamOnHGlobal(hglobal, TRUE, &stream)) && stream) {
        Gdiplus::Image img(stream);
        if (img.GetLastStatus() == Gdiplus::Ok) {
            int cw = rc.right - rc.left;
            int ch = rc.bottom - rc.top;
            int iw = static_cast<int>(img.GetWidth());
            int ih = static_cast<int>(img.GetHeight());
            if (cw > 0 && ch > 0 && iw > 0 && ih > 0) {
                double scale = (std::min)(static_cast<double>(cw) / iw, static_cast<double>(ch) / ih);
                int dw = static_cast<int>(iw * scale);
                int dh = static_cast<int>(ih * scale);
                int dx = rc.left + (cw - dw) / 2;
                int dy = rc.top + (ch - dh) / 2;

                Gdiplus::Graphics g(hdc);
                g.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
                g.DrawImage(&img, dx, dy, dw, dh);
            }
        }
        stream->Release();  // Frees hglobal automatically (fDeleteOnRelease = TRUE)
    } else {
        GlobalFree(hglobal);
    }
}

void refresh_player_controls(bool has_clip, const clipper::Clip* clip) {
    EnableWindow(g_hwnd_btn_play, has_clip ? TRUE : FALSE);
    EnableWindow(g_hwnd_btn_replay, has_clip ? TRUE : FALSE);
    EnableWindow(g_hwnd_btn_delete, has_clip ? TRUE : FALSE);
    EnableWindow(g_hwnd_scrubber, has_clip ? TRUE : FALSE);

    if (has_clip && clip) {
        int max_idx = (std::max)(0, static_cast<int>(clip->frames.size()) - 1);
        g_scrub_updating = true;
        SendMessageW(g_hwnd_scrubber, TBM_SETRANGEMAX, TRUE, max_idx);
        SendMessageW(g_hwnd_scrubber, TBM_SETPOS, TRUE, g_play_index);
        g_scrub_updating = false;

        std::string title = clip->display_label()
                          + "  •  " + std::to_string(clip->frames.size()) + " frames"
                          + "  •  " + clipper::format_bytes(clip->size_bytes);
        SetWindowTextW(g_hwnd_player_title, to_wide(title).c_str());
    } else {
        g_scrub_updating = true;
        SendMessageW(g_hwnd_scrubber, TBM_SETRANGEMAX, TRUE, 0);
        SendMessageW(g_hwnd_scrubber, TBM_SETPOS, TRUE, 0);
        g_scrub_updating = false;
        SetWindowTextW(g_hwnd_player_title, L"No clip selected — press Win+F10 to capture");
    }
    update_time_label(clip);
    InvalidateRect(g_hwnd_canvas, nullptr, FALSE);
}

void load_clip(int index) {
    pause_playback();
    const clipper::Clip* clip = index >= 0 ? g_clips.get_clip(static_cast<std::size_t>(index)) : nullptr;
    if (!clip) {
        g_selected_index = -1;
        g_play_index = 0;
        refresh_player_controls(false, nullptr);
        return;
    }
    g_selected_index = index;
    g_play_index = 0;
    refresh_player_controls(true, clip);
}

void start_playback() {
    const clipper::Clip* clip = g_selected_index >= 0
        ? g_clips.get_clip(static_cast<std::size_t>(g_selected_index))
        : nullptr;
    if (!clip || clip->frames.empty()) return;

    if (g_play_index >= static_cast<int>(clip->frames.size()) - 1) {
        g_play_index = 0;
    }
    g_is_playing = true;
    SetWindowTextW(g_hwnd_btn_play, L"Pause");
    UINT delay_ms = static_cast<UINT>((std::max)(16.0, 1000.0 / (std::max)(1.0, clip->fps)));
    SetTimer(g_hwnd_main, ID_TIMER_PLAYBACK, delay_ms, nullptr);
}

void apply_duration(int seconds) {
    int clamped = g_buffer.set_duration(seconds);
    SendMessageW(g_hwnd_dur_slider, TBM_SETPOS, TRUE, clamped);
    SetWindowTextW(g_hwnd_dur_label, to_wide(clipper::format_duration(clamped)).c_str());
    std::string state = g_capture_paused.load() ? "Paused (5 to resume)" : "Capturing (5 to pause)";
    set_status(state + " | Buffer: " + clipper::format_duration(clamped)
               + " | Capture: Win+F10 | Menu: Ctrl+Z");
    update_ram_indicator();
}

void hide_clip_toast() {
    if (g_hwnd_toast) {
        KillTimer(g_hwnd_main, ID_TIMER_TOAST);
        ShowWindow(g_hwnd_toast, SW_HIDE);
    }
}

void show_toast_message(const std::wstring& title, const std::wstring& subtitle) {
    if (!SHOW_TOAST || !g_hwnd_toast || !g_hwnd_main) return;

    const int toast_w = 248;
    const int toast_h = 68;
    const int margin_x = 18;
    const int margin_y = 18;

    RECT work{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = 0;
        work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }

    int x = work.right - toast_w - margin_x;
    int y = work.bottom - toast_h - margin_y;

    g_toast_title = title;
    g_toast_sub   = subtitle;

    HRGN rgn = CreateRoundRectRgn(0, 0, toast_w + 1, toast_h + 1, 12, 12);
    SetWindowRgn(g_hwnd_toast, rgn, TRUE);

    SetWindowPos(
        g_hwnd_toast,
        HWND_TOPMOST,
        x, y, toast_w, toast_h,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(g_hwnd_toast, SW_SHOWNOACTIVATE);
    InvalidateRect(g_hwnd_toast, nullptr, TRUE);

    KillTimer(g_hwnd_main, ID_TIMER_TOAST);
    SetTimer(g_hwnd_main, ID_TIMER_TOAST, TOAST_DURATION_MS, nullptr);
}

void show_clip_toast(double duration_s) {
    show_toast_message(
        L"Clipped! (" + to_wide(clipper::format_duration(duration_s)) + L")",
        L"Saved to menu  •  Ctrl+Z to view");
}

void toggle_capture_paused() {
    bool now_paused = !g_capture_paused.load();
    g_capture_paused.store(now_paused);
    if (now_paused) {
        g_buffer.clear();
        if (g_hwnd_btn_pause) SetWindowTextW(g_hwnd_btn_pause, L"Resume Capture (5)");
        set_status("Paused (5 to resume) — replay buffer cleared to save RAM");
    } else {
        if (g_hwnd_btn_pause) SetWindowTextW(g_hwnd_btn_pause, L"Pause Capture (5)");
        set_status("Capturing (5 to pause) | Save Clip: Win+F10 | Toggle Menu: Ctrl+Z");
    }
    update_ram_indicator();
}

void capture_clip_now() {
    if (g_capture_paused.load()) {
        set_status("Capture is paused (open menu & press 5 to resume).");
        show_toast_message(L"Capture is paused", L"Open menu & press 5 to resume");
        return;
    }
    auto snap = g_buffer.snapshot();
    if (snap.empty()) {
        set_status("Buffer is empty — wait a moment after startup before clipping.");
        return;
    }

    const clipper::Clip* clip = g_clips.add_clip(now_time_string(), std::move(snap), static_cast<double>(CAPTURE_FPS));
    if (!clip) return;

    std::wstring label = to_wide(clip->display_label());
    int new_idx = static_cast<int>(SendMessageW(g_hwnd_list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())));

    if (PLAY_SOUND) {
        MessageBeep(MB_OK);
    }
    show_clip_toast(clip->duration_s);

    set_status("Captured " + clip->display_label() + " ("
               + std::to_string(clip->frames.size()) + " frames, "
               + clipper::format_bytes(clip->size_bytes) + " in RAM)");

    if (g_selected_index < 0 && new_idx >= 0) {
        SendMessageW(g_hwnd_list, LB_SETCURSEL, new_idx, 0);
        load_clip(new_idx);
    }
    update_ram_indicator();
}

void delete_selected_clip() {
    int sel = static_cast<int>(SendMessageW(g_hwnd_list, LB_GETCURSEL, 0, 0));
    if (sel == LB_ERR) return;

    pause_playback();
    std::size_t freed = g_clips.remove_clip(static_cast<std::size_t>(sel));
    SendMessageW(g_hwnd_list, LB_DELETESTRING, sel, 0);
    set_status("Deleted clip — freed " + clipper::format_bytes(freed) + " from RAM.");

    g_selected_index = -1;
    g_play_index = 0;
    refresh_player_controls(false, nullptr);
    update_ram_indicator();
}

void toggle_menu_window() {
    if (g_menu_visible) {
        pause_playback();
        ShowWindow(g_hwnd_main, SW_HIDE);
        g_menu_visible = false;
    } else {
        ShowWindow(g_hwnd_main, SW_SHOW);
        SetForegroundWindow(g_hwnd_main);
        g_menu_visible = true;
        update_ram_indicator();
    }
}

void layout_controls(int width, int height) {
    int pad = 10;
    int top_h = 34;
    int status_h = 22;
    int list_w = 230;
    int ctrl_h = 34;

    int x = pad;
    int y = pad;

    // Top bar
    MoveWindow(GetDlgItem(g_hwnd_main, ID_DURATION_LABEL), x + 80, y + 4, 50, 24, TRUE);
    MoveWindow(g_hwnd_dur_slider, x + 138, y + 2, 150, 28, TRUE);
    int quit_w = 80;
    int cap_w  = 156;
    int p_w    = 138;
    int quit_x = width - pad - quit_w;
    int cap_x  = quit_x - 6 - cap_w;
    int p_x    = cap_x - 6 - p_w;
    MoveWindow(g_hwnd_btn_quit, quit_x, y + 2, quit_w, 28, TRUE);
    MoveWindow(g_hwnd_btn_capture, cap_x, y + 2, cap_w, 28, TRUE);
    MoveWindow(g_hwnd_btn_pause, p_x, y + 2, p_w, 28, TRUE);

    // Status & RAM row
    y += top_h + 4;
    int ram_w = 340;
    MoveWindow(g_hwnd_status, pad, y, (std::max)(100, width - pad * 2 - ram_w - 8), status_h, TRUE);
    MoveWindow(g_hwnd_ram, width - pad - ram_w, y, ram_w, status_h, TRUE);

    // Main area
    y += status_h + 6;
    int body_h = (std::max)(120, height - y - pad);

    // Left clip list + delete button
    int del_h = 30;
    MoveWindow(g_hwnd_list, pad, y, list_w, (std::max)(60, body_h - del_h - 6), TRUE);
    MoveWindow(g_hwnd_btn_delete, pad, y + body_h - del_h, list_w, del_h, TRUE);

    // Right player area
    int rx = pad + list_w + 12;
    int rw = (std::max)(180, width - rx - pad);
    int title_h = 22;
    MoveWindow(g_hwnd_player_title, rx, y, rw, title_h, TRUE);

    int canvas_y = y + title_h + 4;
    int canvas_h = (std::max)(80, body_h - title_h - ctrl_h - 10);
    MoveWindow(g_hwnd_canvas, rx, canvas_y, rw, canvas_h, TRUE);

    int cy = canvas_y + canvas_h + 6;
    MoveWindow(g_hwnd_btn_play, rx, cy, 72, 28, TRUE);
    MoveWindow(g_hwnd_btn_replay, rx + 78, cy, 72, 28, TRUE);
    int time_w = 96;
    MoveWindow(g_hwnd_time, rx + rw - time_w, cy + 5, time_w, 20, TRUE);
    MoveWindow(g_hwnd_scrubber, rx + 158, cy, (std::max)(60, rw - 158 - time_w - 8), 28, TRUE);
}

LRESULT CALLBACK toast_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        // Dark slate background
        HBRUSH bg = CreateSolidBrush(RGB(26, 28, 36));
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);

        // Subtle border
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(68, 74, 92));
        HGDIOBJ old_pen = SelectObject(hdc, pen);
        HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        RoundRect(hdc, rc.left, rc.top, rc.right - 1, rc.bottom - 1, 12, 12);
        SelectObject(hdc, old_brush);
        SelectObject(hdc, old_pen);
        DeleteObject(pen);

        // Crisp blue accent strip on the left
        RECT accent_rc{rc.left, rc.top, rc.left + 6, rc.bottom};
        HBRUSH accent = CreateSolidBrush(RGB(76, 139, 245));
        FillRect(hdc, &accent_rc, accent);
        DeleteObject(accent);

        SetBkMode(hdc, TRANSPARENT);
        HGDIOBJ old_font = SelectObject(hdc, g_toast_title_font ? g_toast_title_font : GetStockObject(DEFAULT_GUI_FONT));
        SetTextColor(hdc, RGB(242, 245, 250));
        RECT title_rc{rc.left + 18, rc.top + 12, rc.right - 12, rc.top + 38};
        DrawTextW(hdc, g_toast_title.c_str(), -1, &title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(hdc, g_toast_sub_font ? g_toast_sub_font : GetStockObject(DEFAULT_GUI_FONT));
        SetTextColor(hdc, RGB(170, 178, 194));
        RECT sub_rc{rc.left + 18, rc.top + 36, rc.right - 12, rc.bottom - 10};
        DrawTextW(hdc, g_toast_sub.c_str(), -1, &sub_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(hdc, old_font);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK canvas_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        render_canvas_frame(hdc, rc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_font = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            g_font_bold = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                      CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

            HWND lbl = CreateWindowW(L"STATIC", L"Clip Length:", WS_CHILD | WS_VISIBLE,
                                     10, 14, 78, 22, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);

            g_hwnd_dur_label = CreateWindowW(L"STATIC", L"2:00",
                                             WS_CHILD | WS_VISIBLE | SS_CENTER | SS_SUNKEN,
                                             90, 14, 54, 24, hwnd,
                                             reinterpret_cast<HMENU>(ID_DURATION_LABEL), nullptr, nullptr);
            SendMessageW(g_hwnd_dur_label, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);

            g_hwnd_dur_slider = CreateWindowW(TRACKBAR_CLASSW, L"",
                                              WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
                                              152, 12, 190, 28, hwnd,
                                              reinterpret_cast<HMENU>(ID_DURATION_SLIDER), nullptr, nullptr);
            SendMessageW(g_hwnd_dur_slider, TBM_SETRANGEMIN, FALSE, clipper::MIN_CLIP_SECONDS);
            SendMessageW(g_hwnd_dur_slider, TBM_SETRANGEMAX, FALSE, clipper::MAX_CLIP_SECONDS);
            SendMessageW(g_hwnd_dur_slider, TBM_SETTICFREQ, clipper::DURATION_STEP_SECONDS, 0);
            SendMessageW(g_hwnd_dur_slider, TBM_SETPAGESIZE, 0, clipper::DURATION_STEP_SECONDS);
            SendMessageW(g_hwnd_dur_slider, TBM_SETPOS, TRUE, DEFAULT_CLIP_SECONDS);

            g_hwnd_btn_pause = CreateWindowW(L"BUTTON", L"Pause Capture (5)",
                                             WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                             0, 0, 138, 28, hwnd,
                                             reinterpret_cast<HMENU>(ID_BTN_PAUSE), nullptr, nullptr);
            SendMessageW(g_hwnd_btn_pause, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_hwnd_btn_capture = CreateWindowW(L"BUTTON", L"Capture Now (Win+F10)",
                                               WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                               0, 0, 170, 28, hwnd,
                                               reinterpret_cast<HMENU>(ID_BTN_CAPTURE), nullptr, nullptr);
            SendMessageW(g_hwnd_btn_capture, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_hwnd_btn_quit = CreateWindowW(L"BUTTON", L"Quit App",
                                            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                            0, 0, 88, 28, hwnd,
                                            reinterpret_cast<HMENU>(ID_BTN_QUIT), nullptr, nullptr);
            SendMessageW(g_hwnd_btn_quit, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_hwnd_status = CreateWindowW(L"STATIC",
                                          L"Capturing (5 to pause) | Save Clip: Win+F10 | Menu: Ctrl+Z (Undo overlap)",
                                          WS_CHILD | WS_VISIBLE | SS_LEFT,
                                          0, 0, 400, 20, hwnd,
                                          reinterpret_cast<HMENU>(ID_STATUS_LABEL), nullptr, nullptr);
            SendMessageW(g_hwnd_status, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_hwnd_ram = CreateWindowW(L"STATIC", L"Buffer: 0.0 MB | Clips: 0 (0.0 MB) | Total: 0.0 MB",
                                       WS_CHILD | WS_VISIBLE | SS_RIGHT,
                                       0, 0, 340, 20, hwnd,
                                       reinterpret_cast<HMENU>(ID_RAM_LABEL), nullptr, nullptr);
            SendMessageW(g_hwnd_ram, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_hwnd_list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                          WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                          0, 0, 230, 400, hwnd,
                                          reinterpret_cast<HMENU>(ID_CLIP_LIST), nullptr, nullptr);
            SendMessageW(g_hwnd_list, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            g_hwnd_btn_delete = CreateWindowW(L"BUTTON", L"Delete Selected Clip",
                                              WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                              0, 0, 230, 30, hwnd,
                                              reinterpret_cast<HMENU>(ID_BTN_DELETE), nullptr, nullptr);
            SendMessageW(g_hwnd_btn_delete, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            EnableWindow(g_hwnd_btn_delete, FALSE);

            g_hwnd_player_title = CreateWindowW(L"STATIC", L"No clip selected — press Win+F10 to capture",
                                                WS_CHILD | WS_VISIBLE | SS_LEFT,
                                                0, 0, 400, 22, hwnd,
                                                reinterpret_cast<HMENU>(ID_PLAYER_TITLE), nullptr, nullptr);
            SendMessageW(g_hwnd_player_title, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);

            g_hwnd_canvas = CreateWindowW(L"ClipperCanvasClass", L"",
                                          WS_CHILD | WS_VISIBLE | WS_BORDER,
                                          0, 0, 400, 300, hwnd,
                                          reinterpret_cast<HMENU>(ID_PLAYER_CANVAS), nullptr, nullptr);

            g_hwnd_btn_play = CreateWindowW(L"BUTTON", L"Play",
                                            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                            0, 0, 72, 28, hwnd,
                                            reinterpret_cast<HMENU>(ID_BTN_PLAY), nullptr, nullptr);
            SendMessageW(g_hwnd_btn_play, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            EnableWindow(g_hwnd_btn_play, FALSE);

            g_hwnd_btn_replay = CreateWindowW(L"BUTTON", L"Replay",
                                              WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                              0, 0, 72, 28, hwnd,
                                              reinterpret_cast<HMENU>(ID_BTN_REPLAY), nullptr, nullptr);
            SendMessageW(g_hwnd_btn_replay, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            EnableWindow(g_hwnd_btn_replay, FALSE);

            g_hwnd_scrubber = CreateWindowW(TRACKBAR_CLASSW, L"",
                                            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
                                            0, 0, 300, 28, hwnd,
                                            reinterpret_cast<HMENU>(ID_SCRUBBER), nullptr, nullptr);
            SendMessageW(g_hwnd_scrubber, TBM_SETRANGEMIN, FALSE, 0);
            SendMessageW(g_hwnd_scrubber, TBM_SETRANGEMAX, FALSE, 0);
            EnableWindow(g_hwnd_scrubber, FALSE);

            g_hwnd_time = CreateWindowW(L"STATIC", L"0:00 / 0:00",
                                        WS_CHILD | WS_VISIBLE | SS_RIGHT,
                                        0, 0, 96, 20, hwnd,
                                        reinterpret_cast<HMENU>(ID_TIME_LABEL), nullptr, nullptr);
            SendMessageW(g_hwnd_time, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

            SetTimer(hwnd, ID_TIMER_RAM, 500, nullptr);
            return 0;
        }

        case WM_SIZE:
            layout_controls(LOWORD(lParam), HIWORD(lParam));
            InvalidateRect(g_hwnd_canvas, nullptr, FALSE);
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 760;
            mmi->ptMinTrackSize.y = 500;
            return 0;
        }

        case WM_MOUSEWHEEL: {
            short delta = GET_WHEEL_DELTA_WPARAM(wParam);
            int step = delta > 0 ? 1 : -1;
            int current = g_buffer.stats().duration_seconds;
            apply_duration(clipper::step_duration(current, step));
            return 0;
        }

        case WM_HSCROLL: {
            HWND src = reinterpret_cast<HWND>(lParam);
            if (src == g_hwnd_dur_slider) {
                int pos = static_cast<int>(SendMessageW(g_hwnd_dur_slider, TBM_GETPOS, 0, 0));
                int snapped = (pos / clipper::DURATION_STEP_SECONDS) * clipper::DURATION_STEP_SECONDS;
                apply_duration(snapped);
            } else if (src == g_hwnd_scrubber && !g_scrub_updating) {
                const clipper::Clip* clip = g_selected_index >= 0
                    ? g_clips.get_clip(static_cast<std::size_t>(g_selected_index))
                    : nullptr;
                if (clip && !clip->frames.empty()) {
                    g_play_index = static_cast<int>(SendMessageW(g_hwnd_scrubber, TBM_GETPOS, 0, 0));
                    update_time_label(clip);
                    InvalidateRect(g_hwnd_canvas, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int notif = HIWORD(wParam);
            if (id == ID_BTN_PAUSE) {
                toggle_capture_paused();
            } else if (id == ID_BTN_CAPTURE) {
                capture_clip_now();
            } else if (id == ID_BTN_QUIT) {
                DestroyWindow(hwnd);
            } else if (id == ID_BTN_DELETE) {
                delete_selected_clip();
            } else if (id == ID_BTN_PLAY) {
                if (g_is_playing) pause_playback();
                else start_playback();
            } else if (id == ID_BTN_REPLAY) {
                g_play_index = 0;
                start_playback();
            } else if (id == ID_CLIP_LIST && notif == LBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(g_hwnd_list, LB_GETCURSEL, 0, 0));
                load_clip(sel == LB_ERR ? -1 : sel);
            }
            return 0;
        }

        case WM_HOTKEY:
            if (wParam == ID_HOTKEY_CLIP) {
                capture_clip_now();
            } else if (wParam == ID_HOTKEY_MENU) {
                toggle_menu_window();
            }
            return 0;

        case WM_TIMER:
            if (wParam == ID_TIMER_RAM) {
                if (g_menu_visible) update_ram_indicator();
            } else if (wParam == ID_TIMER_TOAST) {
                hide_clip_toast();
            } else if (wParam == ID_TIMER_PLAYBACK && g_is_playing) {
                const clipper::Clip* clip = g_selected_index >= 0
                    ? g_clips.get_clip(static_cast<std::size_t>(g_selected_index))
                    : nullptr;
                if (!clip || clip->frames.empty()) {
                    pause_playback();
                    return 0;
                }
                g_scrub_updating = true;
                SendMessageW(g_hwnd_scrubber, TBM_SETPOS, TRUE, g_play_index);
                g_scrub_updating = false;
                update_time_label(clip);
                InvalidateRect(g_hwnd_canvas, nullptr, FALSE);

                if (g_play_index >= static_cast<int>(clip->frames.size()) - 1) {
                    pause_playback();
                } else {
                    ++g_play_index;
                }
            }
            return 0;

        case WM_CLOSE:
            // Closing the window hides it so the replay buffer keeps running
            pause_playback();
            ShowWindow(hwnd, SW_HIDE);
            g_menu_visible = false;
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, ID_TIMER_PLAYBACK);
            KillTimer(hwnd, ID_TIMER_RAM);
            KillTimer(hwnd, ID_TIMER_TOAST);
            UnregisterHotKey(hwnd, ID_HOTKEY_CLIP);
            UnregisterHotKey(hwnd, ID_HOTKEY_MENU);
            if (g_hwnd_toast) {
                DestroyWindow(g_hwnd_toast);
                g_hwnd_toast = nullptr;
            }
            if (g_font) DeleteObject(g_font);
            if (g_font_bold) DeleteObject(g_font_bold);
            if (g_toast_title_font) DeleteObject(g_toast_title_font);
            if (g_toast_sub_font) DeleteObject(g_toast_sub_font);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    Gdiplus::GdiplusStartupInput gsi{};
    if (Gdiplus::GdiplusStartup(&g_gdiplus_token, &gsi, nullptr) != Gdiplus::Ok) {
        MessageBoxW(nullptr, L"Failed to initialize GDI+.", L"Screen Clipper", MB_ICONERROR);
        return 1;
    }
    g_has_jpeg_clsid = get_encoder_clsid(L"image/jpeg", &g_jpeg_clsid);
    if (!g_has_jpeg_clsid) {
        MessageBoxW(nullptr, L"GDI+ JPEG encoder not found.", L"Screen Clipper", MB_ICONERROR);
        Gdiplus::GdiplusShutdown(g_gdiplus_token);
        return 1;
    }

    WNDCLASSEXW canvas_wc{};
    canvas_wc.cbSize = sizeof(canvas_wc);
    canvas_wc.lpfnWndProc = canvas_proc;
    canvas_wc.hInstance = hInstance;
    canvas_wc.lpszClassName = L"ClipperCanvasClass";
    canvas_wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassExW(&canvas_wc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = main_wnd_proc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"ScreenClipperMainClass";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    RegisterClassExW(&wc);

    g_hwnd_main = CreateWindowExW(
        0,
        L"ScreenClipperMainClass",
        L"Screen Replay Buffer Clipper (C++17 / In-Memory Viewer)",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 960, 640,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_hwnd_main) {
        Gdiplus::GdiplusShutdown(g_gdiplus_token);
        return 1;
    }

    WNDCLASSEXW toast_wc{};
    toast_wc.cbSize = sizeof(toast_wc);
    toast_wc.lpfnWndProc = toast_wnd_proc;
    toast_wc.hInstance = hInstance;
    toast_wc.lpszClassName = L"ScreenClipperToastClass";
    toast_wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassExW(&toast_wc);

    g_toast_title_font = CreateFontW(19, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_toast_sub_font = CreateFontW(13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    g_hwnd_toast = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
        L"ScreenClipperToastClass",
        L"",
        WS_POPUP,
        0, 0, 248, 68,
        nullptr, nullptr, hInstance, nullptr);
    if (g_hwnd_toast) {
        SetLayeredWindowAttributes(g_hwnd_toast, 0, 238, LWA_ALPHA);
    }

    if (!RegisterHotKey(g_hwnd_main, ID_HOTKEY_CLIP, CLIP_HOTKEY_MODS, CLIP_HOTKEY_VK)) {
        MessageBoxW(g_hwnd_main,
                    L"Could not register clip hotkey (Win+F10). Another app may be using it.",
                    L"Hotkey Warning", MB_ICONWARNING);
    }
    if (!RegisterHotKey(g_hwnd_main, ID_HOTKEY_MENU, MENU_HOTKEY_MODS, MENU_HOTKEY_VK)) {
        MessageBoxW(g_hwnd_main,
                    L"Could not register menu hotkey (Ctrl+Z). Another app may be using it.",
                    L"Hotkey Warning", MB_ICONWARNING);
    }

    if (!START_MENU_HIDDEN) {
        ShowWindow(g_hwnd_main, SW_SHOW);
        UpdateWindow(g_hwnd_main);
    }

    g_capture_thread = std::thread(capture_loop);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (g_menu_visible && g_hwnd_main && GetActiveWindow() == g_hwnd_main &&
            msg.message == WM_KEYDOWN && (msg.wParam == '5' || msg.wParam == VK_NUMPAD5) &&
            (msg.lParam & (1LL << 30)) == 0) {
            toggle_capture_paused();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_stop.store(true);
    if (g_capture_thread.joinable()) {
        g_capture_thread.join();
    }

    Gdiplus::GdiplusShutdown(g_gdiplus_token);
    return 0;
}
