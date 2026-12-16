#pragma once

#include "app_types.h"
#include "composition_rate.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <thread>

struct IDXGIOutput;
#include <vector>

namespace crg {

	class Overlay {
	public:
		Overlay() = default;
		Overlay(const Overlay&) = delete;
		Overlay& operator=(const Overlay&) = delete;
		~Overlay();

		bool RegisterWindowClass(HINSTANCE instance);
		bool Create(HINSTANCE instance, OverlayMode mode);
		void Destroy();

		void SetMode(OverlayMode mode);
		// Forces a surface update on every Nth vertical blank of the player's
		// display (clamped to kMinUpdateInterval..kMaxUpdateInterval).
		void SetUpdateInterval(unsigned int vsyncs);
		void ShowFor(const PlayerWindow& player, const RefreshRate& refreshRate);
		void Hide();
		// Monitor handles and DXGI outputs can be replaced by a display change.
		void OnDisplayChange();

		[[nodiscard]] HWND Window() const { return window_; }
		[[nodiscard]] bool IsVisible() const { return visible_; }

	private:
		static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
		LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

		[[nodiscard]] BYTE Alpha() const;
		[[nodiscard]] RECT CalculateRect(const RECT& monitor) const;
		// True when the overlay lost its place above every window that
		// overlaps it, so it has to be raised again.
		[[nodiscard]] bool NeedsRaise() const;

		// Render thread: repaints the surface once per DWM composition pass, so the
		// UI thread never blocks in DwmFlush.
		bool StartRenderThread();
		void StopRenderThread();
		void RenderLoop(HWND window);
		void RenderFrame(HWND window, HDC dc);
		void PaintVisibleGradient(HWND window, HDC dc);
		// Blocks until the given number of vertical blanks of the player's
		// display have passed.
		void WaitForVBlanks(unsigned int count);
		[[nodiscard]] IDXGIOutput* TargetOutput();
		void ReleaseTargetOutput();

		HWND window_ = nullptr;
		std::atomic<OverlayMode> mode_{ OverlayMode::NearInvisible };
		bool visible_ = false;
		HWND currentPlayer_ = nullptr;
		RECT lastRect_{};

		std::thread renderThread_;
		// Manual-reset event: signaled while the overlay is visible or stopping.
		HANDLE renderEvent_ = nullptr;
		std::atomic<bool> stopRendering_{ false };

		// Written by the UI thread, read by the render thread.
		std::atomic<HMONITOR> targetMonitor_{ nullptr };
		std::atomic<double> refreshPeriodSeconds_{ 1.0 / 60.0 };
		std::atomic<unsigned int> updateInterval_{ kMinUpdateInterval };
		std::atomic<unsigned int> displayGeneration_{ 0 };

		// Owned by the render thread.
		unsigned int animationPhase_ = 0;
		std::vector<std::uint32_t> gradientPixels_;
		IDXGIOutput* output_ = nullptr;
		HMONITOR outputMonitor_ = nullptr;
		unsigned int outputGeneration_ = 0;
		HANDLE frameTimer_ = nullptr;
	};

} // namespace crg
