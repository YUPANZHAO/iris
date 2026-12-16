#include "windows_video_render_node.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <cstring>
#include <future>
#include <thread>

extern "C" {
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace iris::media_graph {

struct WindowsVideoRenderNode::InputPort final : MediaPort {
    InputPort() : MediaPort("in") {}

    std::mutex lifecycle;
    std::thread worker;
    std::atomic<int> error{0};
    std::atomic<uint64_t> rendered{0};
    std::mutex mutex;
    HWND window = nullptr;
    MediaPacketPtr pending;

    void OnPacket(MediaPacketPtr packet) override {
        if (!packet || packet->type != MediaType::VIDEO ||
            !std::holds_alternative<VideoFrameParams>(packet->params)) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (!window) return;
        // Coalesce updates while the UI is busy. Never queue a whole video stream.
        bool notify = !pending;
        pending = std::move(packet);
        if (notify && !PostMessageW(window, WM_APP, 0, 0)) {
            pending.reset();
            error = -EIO;
        }
    }

    // All conversion and GDI resources belong to the window thread.
    struct Window {
        InputPort& port;
        SwsContext* scale = nullptr;
        BITMAPINFO bitmap{};
        std::vector<uint8_t> source, pixels;

        ~Window() { sws_freeContext(scale); }

        int Convert(const MediaPacket& packet) {
            const auto& p = std::get<VideoFrameParams>(packet.params);
            AVPixelFormat format;
            switch (p.format) {
            case VideoPixelFormat::YUV420P: format = AV_PIX_FMT_YUV420P; break;
            case VideoPixelFormat::NV12:    format = AV_PIX_FMT_NV12; break;
            case VideoPixelFormat::RGB24:   format = AV_PIX_FMT_RGB24; break;
            default: return -EINVAL;
            }
            const int w = p.width, h = p.height;
            const int size = av_image_get_buffer_size(format, w, h, 1);
            if (size < 0 || !packet.payload || packet.payload->size() != static_cast<size_t>(size))
                return -EINVAL;
            const int target = av_image_get_buffer_size(AV_PIX_FMT_BGRA, w, h, 1);
            if (target < 0) return target;
            scale = sws_getCachedContext(scale, w, h, format, w, h, AV_PIX_FMT_BGRA,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!scale) return -ENOMEM;
            // Packed MediaBuffers have no SIMD padding at the end.
            source.resize(static_cast<size_t>(size) + 64);
            std::memcpy(source.data(), packet.payload->data(), size);
            uint8_t* planes[4]{};
            int strides[4]{};
            int ret = av_image_fill_arrays(planes, strides, source.data(), format, w, h, 1);
            if (ret < 0) return ret;
            pixels.resize(static_cast<size_t>(target) + 64);
            uint8_t* dst[4]{pixels.data()};
            int pitch[4]{4 * w};
            ret = sws_scale(scale, planes, strides, 0, h, dst, pitch);
            if (ret != h) return -EIO;
            auto& header = bitmap.bmiHeader;
            header.biSize = sizeof(header);
            header.biWidth = w;
            header.biHeight = -h; // top-down DIB
            header.biPlanes = 1;
            header.biBitCount = 32;
            header.biCompression = BI_RGB;
            return 0;
        }

        void Paint(HWND hwnd, HDC dc) {
            MediaPacketPtr packet;
            {
                std::lock_guard<std::mutex> lock(port.mutex);
                packet.swap(port.pending);
            }
            if (packet) {
                try {
                    port.error = Convert(*packet);
                } catch (...) {
                    port.error = -ENOMEM;
                }
                if (port.error) pixels.clear();
            }
            RECT area{};
            GetClientRect(hwnd, &area);
            if (!area.right || !area.bottom) return;
            auto black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
            if (pixels.empty()) {
                FillRect(dc, &area, black);
                return;
            }
            const int w = bitmap.bmiHeader.biWidth, h = -bitmap.bmiHeader.biHeight;
            const double ratio = std::min(double(area.right) / w, double(area.bottom) / h);
            const int dw = std::max(1, int(w * ratio)), dh = std::max(1, int(h * ratio));
            const int x = (area.right - dw) / 2, y = (area.bottom - dh) / 2;
            int saved = SaveDC(dc);
            ExcludeClipRect(dc, x, y, x + dw, y + dh);
            FillRect(dc, &area, black);
            RestoreDC(dc, saved);
            int lines = StretchDIBits(dc, x, y, dw, dh, 0, 0, w, h, pixels.data(), &bitmap,
                                      DIB_RGB_COLORS, SRCCOPY);
            if (lines == GDI_ERROR) port.error = -EIO;
            else if (packet && lines) ++port.rendered;
        }

        static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
            if (msg == WM_NCCREATE) {
                auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            }
            auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
            switch (msg) {
            case WM_APP:
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            case WM_PAINT: {
                PAINTSTRUCT paint{};
                HDC dc = BeginPaint(hwnd, &paint);
                self->Paint(hwnd, dc);
                EndPaint(hwnd, &paint);
                return 0;
            }
            case WM_PRINTCLIENT:
                self->Paint(hwnd, reinterpret_cast<HDC>(wp));
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY: {
                std::lock_guard<std::mutex> lock(self->port.mutex);
                self->port.window = nullptr;
                self->port.pending.reset();
                PostQuitMessage(0);
                return 0;
            }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    };

    void Run(Config config, std::promise<int> ready) {
        WNDCLASSW wc{};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = Window::Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = L"IrisMediaGraph.Video";
        static const ATOM atom = RegisterClassW(&wc);
        if (!atom) {
            ready.set_value(-EIO);
            return;
        }
        Window state{*this};
        RECT rect{0, 0, config.width, config.height};
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, config.title.c_str(), WS_OVERLAPPEDWINDOW,
                                     CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left,
                                     rect.bottom - rect.top, nullptr, nullptr, wc.hInstance, &state);
        if (!hwnd) {
            ready.set_value(-EIO);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            window = hwnd;
        }
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        ready.set_value(0);
        MSG msg{};
        int status;
        while ((status = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (status < 0) error = -EIO;
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
    }
};

WindowsVideoRenderNode::WindowsVideoRenderNode()
    : MediaNode("WindowsVideoRenderNode"), input_(std::make_shared<InputPort>()) {
    AddPort(input_);
}

WindowsVideoRenderNode::~WindowsVideoRenderNode() { Clear(); }

int WindowsVideoRenderNode::Init(const Config& config) {
    std::lock_guard<std::mutex> lock(input_->lifecycle);
    if (config.width <= 0 || config.height <= 0) return -EINVAL;
    if (running()) return -EBUSY;
    if (input_->worker.joinable()) input_->worker.join();
    input_->error = 0;
    input_->rendered = 0;
    std::promise<int> ready;
    auto result = ready.get_future();
    try {
        input_->worker = std::thread(&InputPort::Run, input_, config, std::move(ready));
    } catch (const std::system_error&) {
        return -EAGAIN;
    }
    return result.get();
}

void WindowsVideoRenderNode::Clear() {
    std::lock_guard<std::mutex> lock(input_->lifecycle);
    {
        std::lock_guard<std::mutex> guard(input_->mutex);
        if (input_->window) PostMessageW(input_->window, WM_CLOSE, 0, 0);
    }
    if (input_->worker.joinable()) input_->worker.join();
}

bool WindowsVideoRenderNode::running() const {
    std::lock_guard<std::mutex> lock(input_->mutex);
    return input_->window != nullptr;
}

int WindowsVideoRenderNode::last_error() const { return input_->error; }
uint64_t WindowsVideoRenderNode::frames_rendered() const { return input_->rendered; }

} // namespace iris::media_graph
