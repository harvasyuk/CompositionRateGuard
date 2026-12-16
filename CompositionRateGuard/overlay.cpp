#include "overlay.h"

#include "app_constants.h"
#include "logging.h"

#include <dwmapi.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace crg {
	namespace {

		// Available since Windows 10 1803; older SDK headers may not define it.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
		constexpr DWORD CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 0x00000002;
#endif

		bool RectsEqual(const RECT& a, const RECT& b) {
			return a.left == b.left && a.top == b.top &&
				a.right == b.right && a.bottom == b.bottom;
		}

		bool IsCloaked(HWND hwnd) {
			DWORD cloaked = 0;
			return SUCCEEDED(DwmGetWindowAttribute(
				hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
		}

		double QpcSeconds(LONGLONG ticks) {
			static const LONGLONG frequency = [] {
				LARGE_INTEGER value{};
				QueryPerformanceFrequency(&value);
				return value.QuadPart;
				}();
			return static_cast<double>(ticks) / static_cast<double>(frequency);
		}

		LONGLONG QpcNow() {
			LARGE_INTEGER value{};
			QueryPerformanceCounter(&value);
			return value.QuadPart;
		}

	} // namespace

	bool Overlay::RegisterWindowClass(HINSTANCE instance) {
		WNDCLASSEXW windowClass{};
		windowClass.cbSize = sizeof(windowClass);
		windowClass.hInstance = instance;
		// A private DC lets the render thread keep one DC for its lifetime
		// instead of acquiring and releasing a cached DC on every frame.
		windowClass.style = CS_OWNDC;
		windowClass.lpfnWndProc = WindowProc;
		windowClass.lpszClassName = kOverlayClass;
		windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		// No background brush: the render thread owns every pixel.
		return RegisterClassExW(&windowClass) != 0;
	}

	bool Overlay::Create(HINSTANCE instance, OverlayMode mode) {
		mode_ = mode;
		constexpr DWORD extendedStyles =
			WS_EX_LAYERED |
			WS_EX_TRANSPARENT |
			WS_EX_NOACTIVATE |
			WS_EX_TOOLWINDOW;

		window_ = CreateWindowExW(
			extendedStyles,
			kOverlayClass,
			L"CompositionRateGuard Overlay",
			WS_POPUP,
			0, 0, 1, 1,
			nullptr,
			nullptr,
			instance,
			this);
		if (window_ == nullptr) {
			return false;
		}

		// Alpha 0 can be optimized away by DWM and does not reliably keep the
		// desired composition rate.
		return SetLayeredWindowAttributes(window_, 0, Alpha(), LWA_ALPHA) != FALSE &&
			StartRenderThread();
	}

	Overlay::~Overlay() {
		StopRenderThread();
	}

	void Overlay::Destroy() {
		// The render thread draws into the window, so it must finish first.
		StopRenderThread();
		if (window_ != nullptr) {
			DestroyWindow(window_);
			window_ = nullptr;
		}
		visible_ = false;
		currentPlayer_ = nullptr;
	}

	void Overlay::SetMode(OverlayMode mode) {
		mode_ = mode;
		lastRect_ = RECT{};
		if (window_ != nullptr) {
			SetLayeredWindowAttributes(window_, 0, Alpha(), LWA_ALPHA);
		}
	}

	void Overlay::SetUpdateInterval(unsigned int vsyncs) {
		updateInterval_ = std::clamp(vsyncs, kMinUpdateInterval, kMaxUpdateInterval);
	}

	void Overlay::OnDisplayChange() {
		++displayGeneration_;
	}

	BYTE Overlay::Alpha() const {
		// Alpha 1 is the least opaque value that is not fully transparent.
		return mode_ == OverlayMode::VisibleTest ? 255 : 1;
	}

	RECT Overlay::CalculateRect(const RECT& monitor) const {
		RECT result = monitor;
		if (mode_ == OverlayMode::NearInvisible) {
			result.left = std::max(monitor.left, monitor.right - 1);
			result.top = std::max(monitor.top, monitor.bottom - 1);
		}
		else {
			result.left = std::max(monitor.left, monitor.right - 200);
			result.top = std::max(monitor.top, monitor.bottom - 40);
		}
		return result;
	}

	void Overlay::ShowFor(const PlayerWindow& player, const RefreshRate& refreshRate) {
		if (window_ == nullptr) {
			return;
		}

		targetMonitor_ = player.monitorHandle;
		const double hz = refreshRate.valid ? refreshRate.Hz() : 0.0;
		refreshPeriodSeconds_ = hz >= 1.0 ? 1.0 / hz : 1.0 / 60.0;

		const RECT overlayRect = CalculateRect(player.monitor);
		const int width = overlayRect.right - overlayRect.left;
		const int height = overlayRect.bottom - overlayRect.top;
		const bool playerChanged = player.hwnd != currentPlayer_;
		const bool rectChanged = !RectsEqual(overlayRect, lastRect_);

		if (!visible_ || playerChanged || rectChanged) {
			SetWindowPos(
				window_,
				HWND_TOPMOST,
				overlayRect.left,
				overlayRect.top,
				width,
				height,
				SWP_NOACTIVATE | SWP_SHOWWINDOW);

			SetEvent(renderEvent_);

			visible_ = true;
			currentPlayer_ = player.hwnd;
			lastRect_ = overlayRect;

			LogFormat(
				L"Overlay shown: mode=%d, rect=(%ld,%ld)-(%ld,%ld), player PID=%lu.",
				static_cast<int>(mode_.load()),
				overlayRect.left, overlayRect.top,
				overlayRect.right, overlayRect.bottom,
				player.pid);
		}
		else if (NeedsRaise()) {
			// Re-asserting the z-order on every poll makes the window manager
			// and DWM process a z-order change each time, so only do it when
			// another window actually covers the overlay.
			SetWindowPos(
				window_,
				HWND_TOPMOST,
				0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
		}
	}

	bool Overlay::NeedsRaise() const {
		if (!IsWindowVisible(window_) ||
			(GetWindowLongPtrW(window_, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
			return true;
		}

		for (HWND above = GetWindow(window_, GW_HWNDPREV);
			above != nullptr;
			above = GetWindow(above, GW_HWNDPREV)) {
			if (!IsWindowVisible(above) || IsCloaked(above)) {
				continue;
			}
			RECT bounds{};
			RECT overlap{};
			if (GetWindowRect(above, &bounds) && IntersectRect(&overlap, &bounds, &lastRect_)) {
				return true;
			}
		}
		return false;
	}

	void Overlay::Hide() {
		if (window_ != nullptr && visible_) {
			// The render thread finishes its current frame, then waits.
			ResetEvent(renderEvent_);
			ShowWindow(window_, SW_HIDE);
			visible_ = false;
			Log(L"Overlay hidden.");
		}
		currentPlayer_ = nullptr;
	}

	bool Overlay::StartRenderThread() {
		renderEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (renderEvent_ == nullptr) {
			return false;
		}

		stopRendering_ = false;
		const HWND window = window_;
		renderThread_ = std::thread([this, window] { RenderLoop(window); });
		return true;
	}

	void Overlay::StopRenderThread() {
		if (renderThread_.joinable()) {
			stopRendering_ = true;
			SetEvent(renderEvent_);
			renderThread_.join();
		}
		if (renderEvent_ != nullptr) {
			CloseHandle(renderEvent_);
			renderEvent_ = nullptr;
		}
	}

	void Overlay::RenderLoop(HWND window) {
		// With CS_OWNDC this is the window's private DC; it stays valid until the
		// window is destroyed, which happens only after this thread has exited.
		HDC dc = GetDC(window);
		frameTimer_ = CreateWaitableTimerExW(
			nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
		if (frameTimer_ == nullptr) {
			frameTimer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
		}

		while (WaitForSingleObject(renderEvent_, INFINITE) == WAIT_OBJECT_0 &&
			!stopRendering_) {
			const LONGLONG frameStart = QpcNow();
			if (dc != nullptr) {
				RenderFrame(window, dc);
			}

			// Block until DWM has composed the new content, so exactly one update
			// is submitted per composition pass.
			const HRESULT flushed = DwmFlush();

			// Each pass normally lasts one refresh period, because the previous
			// DwmFlush returned right after a composition. DwmFlush can fail, or
			// return without waiting when DWM does not compose the update (for
			// example while the display is off); pace by vertical blank then
			// instead of spinning a CPU core.
			if (FAILED(flushed) ||
				QpcSeconds(QpcNow() - frameStart) < refreshPeriodSeconds_ * 0.5) {
				WaitForVBlanks(1);
			}

			// Skip vertical blanks between forced updates when configured to.
			const unsigned int interval = updateInterval_;
			if (interval > 1) {
				WaitForVBlanks(interval - 1);
			}
		}

		ReleaseTargetOutput();
		if (frameTimer_ != nullptr) {
			CloseHandle(frameTimer_);
			frameTimer_ = nullptr;
		}
		if (dc != nullptr) {
			ReleaseDC(window, dc);
		}
	}

	void Overlay::WaitForVBlanks(unsigned int count) {
		IDXGIOutput* output = TargetOutput();
		for (unsigned int index = 0; index < count && !stopRendering_; ++index) {
			const double period = refreshPeriodSeconds_;
			const LONGLONG start = QpcNow();
			if (output != nullptr) {
				output->WaitForVBlank();
			}

			// WaitForVBlank can also return at once, for example while the display
			// is off. Never let a wait end much sooner than one refresh period.
			const double remaining = period - QpcSeconds(QpcNow() - start);
			if (remaining <= period * 0.5) {
				continue;
			}
			if (frameTimer_ != nullptr) {
				LARGE_INTEGER dueTime{};
				// Negative due times are relative, in 100 ns units.
				dueTime.QuadPart = -static_cast<LONGLONG>(remaining * 1e7);
				if (SetWaitableTimer(frameTimer_, &dueTime, 0, nullptr, nullptr, FALSE) &&
					WaitForSingleObject(frameTimer_, INFINITE) == WAIT_OBJECT_0) {
					continue;
				}
			}
			Sleep(static_cast<DWORD>(std::max(1.0, remaining * 1000.0)));
		}
	}

	IDXGIOutput* Overlay::TargetOutput() {
		const HMONITOR monitor = targetMonitor_;
		const unsigned int generation = displayGeneration_;
		// Cached, including a failed lookup, until the monitor or display
		// configuration changes.
		if (outputMonitor_ == monitor && outputGeneration_ == generation) {
			return output_;
		}

		ReleaseTargetOutput();
		outputMonitor_ = monitor;
		outputGeneration_ = generation;
		if (monitor == nullptr) {
			return nullptr;
		}

		IDXGIFactory1* factory = nullptr;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
			return nullptr;
		}

		// On hybrid systems the display can hang off either adapter, so look at
		// the outputs of all of them.
		IDXGIAdapter1* adapter = nullptr;
		for (UINT adapterIndex = 0;
			output_ == nullptr && factory->EnumAdapters1(adapterIndex, &adapter) != DXGI_ERROR_NOT_FOUND;
			++adapterIndex) {
			IDXGIOutput* output = nullptr;
			for (UINT outputIndex = 0;
				output_ == nullptr && adapter->EnumOutputs(outputIndex, &output) != DXGI_ERROR_NOT_FOUND;
				++outputIndex) {
				DXGI_OUTPUT_DESC description{};
				if (SUCCEEDED(output->GetDesc(&description)) && description.Monitor == monitor) {
					output_ = output;
				}
				else {
					output->Release();
				}
			}
			adapter->Release();
		}
		factory->Release();

		if (output_ == nullptr) {
			Log(L"No DXGI output found for the player's monitor; pacing by timer.");
		}
		return output_;
	}

	void Overlay::ReleaseTargetOutput() {
		if (output_ != nullptr) {
			output_->Release();
			output_ = nullptr;
		}
		outputMonitor_ = nullptr;
	}

	void Overlay::RenderFrame(HWND window, HDC dc) {
		++animationPhase_;

		// Drawing through the window DC outside WM_PAINT is allowed from any
		// thread and updates the layered window's redirection surface directly.
		if (mode_ == OverlayMode::VisibleTest) {
			PaintVisibleGradient(window, dc);
		}
		else {
			// The near-invisible pixel still changes every frame so DWM sees
			// genuine surface updates rather than a static layered window.
			const BYTE r = static_cast<BYTE>(64u + ((animationPhase_ * 37u) & 0xBFu));
			const BYTE g = static_cast<BYTE>((animationPhase_ * 73u) & 0x3Fu);
			const BYTE b = static_cast<BYTE>(64u + ((animationPhase_ * 109u) & 0xBFu));
			SetPixelV(dc, 0, 0, RGB(r, g, b));
		}
		// GDI batches calls per thread; submit the update before DwmFlush.
		GdiFlush();
	}

	void Overlay::PaintVisibleGradient(HWND window, HDC dc) {
		RECT client{};
		GetClientRect(window, &client);
		const int width = client.right - client.left;
		const int height = client.bottom - client.top;
		if (width <= 0 || height <= 0) {
			return;
		}

		gradientPixels_.resize(static_cast<size_t>(width) * static_cast<size_t>(height));

		// Move a cyclic gradient across the rectangle. The periodic color formula
		// has matching left/right edges, so each cycle wraps without a jump.
		constexpr double pi = 3.14159265358979323846;
		constexpr unsigned int cycleFrames = 120;
		const double phase =
			static_cast<double>(animationPhase_ % cycleFrames) * 2.0 * pi /
			static_cast<double>(cycleFrames);

		const auto channel = [](double value) {
			return static_cast<std::uint32_t>(std::clamp(value, 0.0, 255.0) + 0.5);
			};

		for (int x = 0; x < width; ++x) {
			const double position = width > 1
				? static_cast<double>(x) / static_cast<double>(width - 1)
				: 0.0;
			const double angle = 2.0 * pi * position - phase;
			const double primaryWave = 0.5 + 0.5 * std::sin(angle);
			const double secondaryWave = 0.5 + 0.5 * std::sin(2.0 * angle + 0.8);
			const double movingHighlight = 0.82 + 0.18 * secondaryWave;
			const double baseR = (35.0 + 145.0 * primaryWave) * movingHighlight;
			const double baseG = (55.0 + 45.0 * secondaryWave) * movingHighlight;
			const double baseB = (225.0 - 65.0 * primaryWave) * movingHighlight;

			for (int y = 0; y < height; ++y) {
				const double vertical = height > 1
					? 1.0 - 0.15 * static_cast<double>(y) / static_cast<double>(height - 1)
					: 1.0;
				const std::uint32_t r = channel(baseR * vertical);
				const std::uint32_t g = channel(baseG * vertical);
				const std::uint32_t b = channel(baseB * vertical);

				// A 32-bit BI_RGB DIB uses little-endian B, G, R, unused bytes.
				gradientPixels_[static_cast<size_t>(y) * static_cast<size_t>(width) +
					static_cast<size_t>(x)] =
					(r << 16) | (g << 8) | b;
			}
		}

		BITMAPINFO bitmap{};
		bitmap.bmiHeader.biSize = sizeof(bitmap.bmiHeader);
		bitmap.bmiHeader.biWidth = width;
		bitmap.bmiHeader.biHeight = -height;
		bitmap.bmiHeader.biPlanes = 1;
		bitmap.bmiHeader.biBitCount = 32;
		bitmap.bmiHeader.biCompression = BI_RGB;

		SetDIBitsToDevice(
			dc,
			0, 0,
			static_cast<DWORD>(width), static_cast<DWORD>(height),
			0, 0,
			0, static_cast<UINT>(height),
			gradientPixels_.data(),
			&bitmap,
			DIB_RGB_COLORS);
	}

	LRESULT CALLBACK Overlay::WindowProc(
		HWND hwnd,
		UINT message,
		WPARAM wParam,
		LPARAM lParam) {
		Overlay* overlay = reinterpret_cast<Overlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
		if (message == WM_NCCREATE) {
			const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
			overlay = static_cast<Overlay*>(create->lpCreateParams);
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(overlay));
			if (overlay != nullptr) {
				overlay->window_ = hwnd;
			}
		}

		return overlay != nullptr
			? overlay->HandleMessage(hwnd, message, wParam, lParam)
			: DefWindowProcW(hwnd, message, wParam, lParam);
	}

	LRESULT Overlay::HandleMessage(
		HWND hwnd,
		UINT message,
		WPARAM wParam,
		LPARAM lParam) {
		switch (message) {
		case WM_NCHITTEST:
			return HTTRANSPARENT;
		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE;
		case WM_NCDESTROY: {
			const LRESULT result = DefWindowProcW(hwnd, message, wParam, lParam);
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
			window_ = nullptr;
			return result;
		}
		default:
			return DefWindowProcW(hwnd, message, wParam, lParam);
		}
	}

} // namespace crg
