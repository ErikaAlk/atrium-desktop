#include "ui/window_snapshot.h"

#include "log.h"
#include "render/gpu.h"
#include "settings.h"
#include "win32_path.h"

#include <dwmapi.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <numbers>
#include <memory>
#include <thread>
#include <utility>

namespace atrium {

namespace {

// Coverage of a rounded rectangle (0..w, 0..h, corners r) at the centre of pixel (x, y).
float RoundedCoverage(int x, int y, int w, int h, float r)
{
    if (r <= 0.5f)
        return 1.f;
    float px = float(x) + 0.5f, py = float(y) + 0.5f;
    float cx = std::clamp(px, r, float(w) - r), cy = std::clamp(py, r, float(h) - r);
    float d = std::hypot(px - cx, py - cy);
    return std::clamp(r + 0.5f - d, 0.f, 1.f);
}

// Area average of `src` (sw x sh BGRA, stride sw) into tw x th.
enum class SnapshotAlpha { Opaque, Premultiplied };

std::vector<uint8_t> Shrink(const uint8_t* src, int sw, int sh, int stride, int tw, int th,
                            SnapshotAlpha alpha = SnapshotAlpha::Opaque)
{
    std::vector<uint32_t> sum(size_t(tw) * th * 4, 0), count(size_t(tw) * th, 0);
    std::vector<int> col(static_cast<size_t>(sw));
    for (int x = 0; x < sw; ++x)
        col[size_t(x)] = std::min(tw - 1, int(int64_t(x) * tw / sw));
    for (int y = 0; y < sh; ++y) {
        const int ty = std::min(th - 1, int(int64_t(y) * th / sh));
        const uint8_t* row = src + size_t(y) * stride;
        uint32_t* s = sum.data() + size_t(ty) * tw * 4;
        uint32_t* n = count.data() + size_t(ty) * tw;
        for (int x = 0; x < sw; ++x) {
            const int tx = col[size_t(x)];
            for (int c = 0; c < 4; ++c)
                s[tx * 4 + c] += row[x * 4 + c];
            ++n[tx];
        }
    }
    std::vector<uint8_t> out(size_t(tw) * th * 4);
    for (size_t i = 0; i < size_t(tw) * th; ++i) {
        const uint32_t n = std::max<uint32_t>(1, count[i]);
        for (int c = 0; c < 4; ++c)
            out[i * 4 + c] = uint8_t(sum[i * 4 + c] / n);
        if (alpha == SnapshotAlpha::Opaque)
            out[i * 4 + 3] = 255;
    }
    return out;
}

// All-zero buffers and near-uniform frames (not yet drawn) are blank; 32+ differing pixels indicate content.
bool Blank(const uint8_t* src, int w, int h, int stride)
{
    const uint8_t* mid = src + size_t(h / 2) * stride + size_t(w / 2) * 4;
    bool nonZero = (mid[0] | mid[1] | mid[2] | mid[3]) != 0;
    int diff = 0;
    for (int y = 0; y < h; y += 4)
        for (int x = 0; x < w; x += 4) {
            const uint8_t* p = src + size_t(y) * stride + size_t(x) * 4;
            nonZero = nonZero || (p[0] | p[1] | p[2] | p[3]) != 0;
            if ((std::abs(p[0] - mid[0]) > 6 || std::abs(p[1] - mid[1]) > 6 || std::abs(p[2] - mid[2]) > 6) && ++diff >= 32)
                return false;
        }
    return !nonZero || diff < 32;
}

} // namespace

// A box's Gaussian blur, axis by axis (the corners' rounding is lost in the blur).
IconImage SoftShadow(int w, int h)
{
    const int pad = kShadowPad / 2, sw = std::max(1, w / 2), sh = std::max(1, h / 2);
    IconImage s;
    s.width = sw + 2 * pad;
    s.height = sh + 2 * pad;
    s.bgra.assign(size_t(s.width) * s.height * 4, 0);
    const float sigma = float(pad) / 2.6f;
    auto edge = [&](float v, float len) {
        auto erfAt = [&](float t) { return 0.5f * (1 + std::erf(t / (sigma * std::numbers::sqrt2_v<float>))); };
        return erfAt(v) - erfAt(v - len);
    };
    std::vector<float> fx(static_cast<size_t>(s.width)), fy(static_cast<size_t>(s.height));
    for (int x = 0; x < s.width; ++x)
        fx[size_t(x)] = edge(float(x) + 0.5f - float(pad), float(sw));
    for (int y = 0; y < s.height; ++y)
        fy[size_t(y)] = edge(float(y) + 0.5f - float(pad), float(sh));
    for (int y = 0; y < s.height; ++y)
        for (int x = 0; x < s.width; ++x)
            s.bgra[(size_t(y) * s.width + x) * 4 + 3] = uint8_t(std::lround(255 * std::clamp(fx[size_t(x)] * fy[size_t(y)], 0.f, 1.f)));
    return s;
}

namespace {

WindowPicture Finish(std::vector<uint8_t> pixels, int w, int h, float radius, bool shadow = true)
{
    WindowPicture p;
    p.width = w;
    p.height = h;
    p.image.width = w + 2 * kPicturePad;
    p.image.height = h + 2 * kPicturePad;
    p.image.bgra.assign(size_t(p.image.width) * p.image.height * 4, 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float a = RoundedCoverage(x, y, w, h, radius);
            const uint8_t* s = &pixels[(size_t(y) * w + x) * 4];
            uint8_t* d = &p.image.bgra[(size_t(y + kPicturePad) * p.image.width + x + kPicturePad) * 4];
            d[0] = uint8_t(std::lround(s[0] * a));
            d[1] = uint8_t(std::lround(s[1] * a));
            d[2] = uint8_t(std::lround(s[2] * a));
            d[3] = uint8_t(std::lround(s[3] * a));
        }
    if (shadow)
        p.shadow = SoftShadow(w, h);
    p.ok = true;
    return p;
}

// The window's own corners, px: rounded on Windows 11 (unless maximized, or the app asks otherwise),
// square before.
float CornerRadius(HWND window)
{
    if (IsZoomed(window))
        return 0;
    static const bool kEleven = [] {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        OSVERSIONINFOW v{sizeof(v)};
        auto get = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        return get && get(&v) == 0 && v.dwBuildNumber >= 22000;
    }();
    if (!kEleven)
        return 0;
    DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DEFAULT;
    DwmGetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
    if (pref == DWMWCP_DONOTROUND)
        return 0;
    return (pref == DWMWCP_ROUNDSMALL ? 4.f : 8.f) * float(GetDpiForWindow(window)) / 96.f;
}

bool CanPrintWindow(HWND window) { return IsWindow(window) && !IsIconic(window) && IsWindowVisible(window) && !IsHungAppWindow(window); }

// 从合成器读取单个窗口，避免要求应用重新绘制窗口内容。
WindowPicture CaptureComposed(HWND window, int largeMax, Gpu& gpu)
{
    namespace capture = winrt::Windows::Graphics::Capture;
    namespace dx = winrt::Windows::Graphics::DirectX;
    if (!IsWindowVisible(window) || IsIconic(window))
        return {};
    if (!gpu.device)
        gpu = Gpu::ForMonitor(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST));
    auto interop = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    capture::GraphicsCaptureItem item{nullptr};
    if (FAILED(interop->CreateForWindow(window, winrt::guid_of<capture::GraphicsCaptureItem>(), winrt::put_abi(item))))
        return {};
    const auto size = item.Size();
    if (size.Width <= 0 || size.Height <= 0)
        return {};
    winrt::com_ptr<IInspectable> inspectable;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(gpu.device.as<IDXGIDevice>().get(), inspectable.put()));
    auto pool = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(inspectable.as<dx::Direct3D11::IDirect3DDevice>(),
                                                                        dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, size);
    auto ready = std::make_shared<winrt::handle>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    auto subscription = pool.FrameArrived(winrt::auto_revoke, [ready](auto&&, auto&&) { SetEvent(ready->get()); });
    auto session = pool.CreateCaptureSession(item);
    auto cursor = session.try_as<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2>();
    auto border = session.try_as<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession3>();
    auto start = session.as<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession>();
    if (!cursor || !border || FAILED(cursor->put_IsCursorCaptureEnabled(false)) || FAILED(border->put_IsBorderRequired(false)) ||
        FAILED(start->StartCapture()))
        return {};
    const bool arrived = WaitForSingleObject(ready->get(), 300) == WAIT_OBJECT_0;
    capture::Direct3D11CaptureFrame frame{nullptr};
    auto frames = pool.as<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool>();
    if (arrived)
        frames->TryGetNextFrame(reinterpret_cast<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame**>(winrt::put_abi(frame)));
    session.Close();
    if (!frame || frame.ContentSize().Width != size.Width || frame.ContentSize().Height != size.Height)
        return {};
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<ID3D11Texture2D> texture, staging;
    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.put())));
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
    gpu.context->CopyResource(staging.get(), texture.get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(gpu.context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const float scale = std::min(1.f, float(largeMax) / float(std::max(size.Width, size.Height)));
    const int w = std::max(1, int(std::lround(size.Width * scale))), h = std::max(1, int(std::lround(size.Height * scale)));
    auto pixels = Shrink(static_cast<const uint8_t*>(mapped.pData), size.Width, size.Height, int(mapped.RowPitch), w, h,
                         SnapshotAlpha::Premultiplied);
    gpu.context->Unmap(staging.get(), 0);
    wchar_t windowClass[64]{};
    GetClassNameW(window, windowClass, int(std::size(windowClass)));
    if (wcscmp(windowClass, L"AtriumFinderWindow") == 0) {
        // 访达的玻璃透明度属于静止窗口。动画使用实色图像，外轮廓沿用访达的圆角。
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const unsigned alpha = pixels[i + 3];
            if (!alpha) continue;
            for (int c = 0; c < 3; ++c)
                pixels[i + c] = uint8_t(std::min(255u, (pixels[i + c] * 255u + alpha / 2) / alpha));
            pixels[i + 3] = 255;
        }
        const float radius = IsZoomed(window) ? 0.f : float(LoadSettings().cornerRadius) * GetDpiForWindow(window) / 96.f;
        return Finish(std::move(pixels), w, h, std::min(radius * scale, std::min(w, h) * .5f), false);
    }
    return Finish(std::move(pixels), w, h, CornerRadius(window) * scale, false);
}

void LogCaptureFailure(std::unordered_set<HWND>& logged, HWND window, const wchar_t* reason, int w, int h, DWORD err = 0)
{
    if (!logged.insert(window).second)
        return;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    const std::wstring exe = pid ? ProcessImagePath(pid) : L"";
    wchar_t cls[96] = {};
    GetClassNameW(window, cls, int(std::size(cls)));
    Log(L"snapshot: %s for %p err=%lu exe=%s class=%s size=%dx%d", reason, window, err, exe.empty() ? L"?" : exe.c_str(), cls[0] ? cls : L"?", w, h);
}

WindowPicture Capture(HWND window, int maxWidth, int maxHeight, float radius, int largeMax, WindowPicture* large, std::unordered_set<HWND>& logged)
{
    if (!CanPrintWindow(window)) {
        RECT win{};
        GetWindowRect(window, &win);
        LogCaptureFailure(logged, window, L"CanPrintWindow false", win.right - win.left, win.bottom - win.top);
        return {};
    }
    RECT win{}, frame{};
    if (!GetWindowRect(window, &win) || win.right <= win.left || win.bottom <= win.top)
        return {};
    if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) || frame.right <= frame.left || frame.bottom <= frame.top)
        frame = win;
    if (int64_t(win.right) - win.left > 16384 || int64_t(win.bottom) - win.top > 16384)
        return {};
    const int ww = win.right - win.left, wh = win.bottom - win.top;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = ww;
    bi.bmiHeader.biHeight = -wh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!dc || !dib || !bits) {
        if (dib)
            DeleteObject(dib);
        if (dc)
            DeleteDC(dc);
        return {};
    }
    HGDIOBJ old = SelectObject(dc, dib);
    // PW_RENDERFULLCONTENT: what DWM shows, also of windows drawn with the GPU.
    bool printed = false;
    if (!CanPrintWindow(window))
        LogCaptureFailure(logged, window, L"CanPrintWindow false", ww, wh);
    else if (!PrintWindow(window, dc, 2))
        LogCaptureFailure(logged, window, L"PrintWindow FALSE", ww, wh, GetLastError());
    else
        printed = true;
    GdiFlush();
    WindowPicture result;
    if (printed) {
        // The window without its invisible resize borders.
        RECT part{std::max(0L, frame.left - win.left), std::max(0L, frame.top - win.top), std::min<LONG>(ww, frame.right - win.left),
                  std::min<LONG>(wh, frame.bottom - win.top)};
        const int pw = part.right - part.left, ph = part.bottom - part.top;
        const uint8_t* src = static_cast<const uint8_t*>(bits) + (size_t(part.top) * ww + part.left) * 4;
        // Nothing came (some windows cannot be printed), or one plain colour (a window that has not
        // drawn itself yet): no picture.
        if (pw > 0 && ph > 0 && Blank(src, pw, ph, ww * 4)) {
            LogCaptureFailure(logged, window, L"Blank", pw, ph);
        } else if (pw > 0 && ph > 0) {
            const float f = std::min({1.f, float(maxWidth) / float(pw), float(maxHeight) / float(ph)});
            const int tw = std::max(1, int(std::lround(pw * f))), th = std::max(1, int(std::lround(ph * f)));
            result = Finish(Shrink(src, pw, ph, ww * 4, tw, th), tw, th, radius);
            if (largeMax > 0 && large) {
                // Near the window's own size, with its own corners: where it flies to its place.
                const float g = std::min(1.f, float(largeMax) / float(std::max(pw, ph)));
                const int lw = std::max(1, int(std::lround(pw * g))), lh = std::max(1, int(std::lround(ph * g)));
                *large = Finish(Shrink(src, pw, ph, ww * 4, lw, lh), lw, lh, CornerRadius(window) * g, false);
                large->corner = CornerRadius(window) * g;
            }
        }
    }
    SelectObject(dc, old);
    DeleteObject(dib);
    DeleteDC(dc);
    return result;
}

} // namespace

WindowPicture Smaller(const WindowPicture& picture, int largeMax)
{
    if (!picture.ok || std::max(picture.width, picture.height) <= largeMax)
        return picture;
    const float g = float(largeMax) / float(std::max(picture.width, picture.height));
    const int w = std::max(1, int(std::lround(picture.width * g))), h = std::max(1, int(std::lround(picture.height * g)));
    const int stride = picture.image.width * 4;
    const uint8_t* src = picture.image.bgra.data() + size_t(kPicturePad) * stride + size_t(kPicturePad) * 4;
    WindowPicture out = Finish(Shrink(src, picture.width, picture.height, stride, w, h), w, h, picture.corner * g, false);
    out.corner = picture.corner * g;
    return out;
}

bool CopyVisibleFinderColors(HWND window, RECT frame, WindowPicture& picture)
{
    wchar_t name[64]{};
    GetClassNameW(window, name, int(std::size(name)));
    if (wcscmp(name, L"AtriumFinderWindow") || GetForegroundWindow() != window)
        return false;
    DWORD affinity{};
    if (!GetWindowDisplayAffinity(window, &affinity) || affinity != WDA_NONE)
        return false;
    const int width = frame.right - frame.left, height = frame.bottom - frame.top;
    if (width <= 0 || height <= 0 || !picture.ok)
        return false;
    MONITORINFO monitor{sizeof(monitor)};
    RECT overlap{};
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor) ||
        !IntersectRect(&overlap, &monitor.rcMonitor, &frame) || !EqualRect(&overlap, &frame))
        return false;
    for (HWND above = GetWindow(window, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV)) {
        RECT bounds{};
        if (!IsWindowVisible(above) || IsIconic(above) || !GetWindowRect(above, &bounds) || !IntersectRect(&overlap, &bounds, &frame))
            continue;
        DWORD cloaked{};
        if (SUCCEEDED(DwmGetWindowAttribute(above, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
            continue;
        RECT region{};
        if (GetWindowRgnBox(above, &region) == NULLREGION)
            continue;
        OffsetRect(&region, bounds.left, bounds.top);
        if (!IsRectEmpty(&region) && !IntersectRect(&overlap, &region, &frame))
            continue;
        return false;
    }
    HDC screen = GetDC(nullptr);
    HDC copy = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), picture.width, -picture.height, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(copy, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ original = bitmap && copy ? SelectObject(copy, bitmap) : nullptr;
    bool copied = false;
    if (original) {
        SetStretchBltMode(copy, HALFTONE);
        SetBrushOrgEx(copy, 0, 0, nullptr);
        copied = StretchBlt(copy, 0, 0, picture.width, picture.height, screen, frame.left, frame.top,
                            width, height, SRCCOPY | CAPTUREBLT) && GdiFlush();
        if (copied) {
            auto* rgb = static_cast<const uint8_t*>(bits);
            for (int y = 0; y < picture.height; ++y) {
                uint8_t* dest = picture.image.bgra.data() + 4 * (size_t(y + kPicturePad) * picture.image.width + kPicturePad);
                for (int x = 0; x < picture.width; ++x, rgb += 4, dest += 4)
                    for (int c = 0; c < 3; ++c)
                        dest[c] = uint8_t((rgb[c] * dest[3] + 127) / 255);
            }
        }
        SelectObject(copy, original);
    }
    if (bitmap) DeleteObject(bitmap);
    if (copy) DeleteDC(copy);
    ReleaseDC(nullptr, screen);
    return copied;
}

WindowPicture PlaceholderPicture(const IconImage& icon, int width, int height, bool dark)
{
    std::vector<uint8_t> px(size_t(width) * height * 4);
    const uint8_t tone = dark ? 0x2C : 0xF2;
    for (size_t i = 0; i < size_t(width) * height; ++i) {
        px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = tone;
        px[i * 4 + 3] = 255;
    }
    if (!icon.Empty()) {
        // The icon (premultiplied) over the panel, in the middle.
        const int ox = (width - icon.width) / 2, oy = (height - icon.height) / 2;
        for (int y = 0; y < icon.height; ++y)
            for (int x = 0; x < icon.width; ++x) {
                const int dx = ox + x, dy = oy + y;
                if (dx < 0 || dy < 0 || dx >= width || dy >= height)
                    continue;
                const uint8_t* s = &icon.bgra[(size_t(y) * icon.width + x) * 4];
                uint8_t* d = &px[(size_t(dy) * width + dx) * 4];
                const int inv = 255 - s[3];
                for (int c = 0; c < 3; ++c)
                    d[c] = uint8_t(std::min(255, s[c] + d[c] * inv / 255));
            }
    }
    return Finish(std::move(px), width, height, float(std::max(6, width / 24)));
}

WindowSnapshots::WindowSnapshots(HWND notify, UINT message, Source source) : notify_(notify), message_(message), source_(source), worker_([this] { Worker(); }) {}

WindowSnapshots::~WindowSnapshots()
{
    std::unique_lock lk(lock_);
    stop_ = true;
    lk.unlock();
    cv_.notify_all();
    if (worker_.joinable())
        worker_.join();
}

void WindowSnapshots::Request(HWND window, int maxWidth, int maxHeight, float radius, int largeMax)
{
    // PrintWindow waits for the window's thread: a hung one would hold the worker and its bitmap for good.
    if (!window || IsIconic(window) || IsHungAppWindow(window))
        return;
    std::unique_lock lk(lock_);
    if (stop_ || !notify_ || pending_.contains(window) || queue_.size() >= 32)
        return;
    pending_.insert(window);
    queue_.push_back(Job{window, maxWidth, maxHeight, largeMax, radius});
    lk.unlock();
    cv_.notify_one();
}

void WindowSnapshots::Worker()
{
    // Physical px of every monitor, as the window's own picture is.
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    Gpu gpu;
    std::unordered_set<HWND> loggedFailures;
    for (;;) {
        Job job{};
        {
            std::unique_lock lk(lock_);
            cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
            if (stop_)
                return;
            job = queue_.front();
            queue_.pop_front();
        }
        WindowPicture large, p;
        if (source_ == Source::Compositor) {
            large = CaptureComposed(job.window, job.largeMax, gpu);
        } else {
            p = Capture(job.window, job.maxWidth, job.maxHeight, job.radius, job.largeMax, &large, loggedFailures);
        }
        std::lock_guard g(lock_);
        pending_.erase(job.window);
        if (stop_ || !notify_)
            return;
        done_.push_back(Result{job.window, std::move(p), std::move(large)});
        PostMessageW(notify_, message_, 0, 0);
    }
}

std::vector<WindowSnapshots::Result> WindowSnapshots::Take()
{
    std::lock_guard g(lock_);
    return std::exchange(done_, {});
}

} // namespace atrium
