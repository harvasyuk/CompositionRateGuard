#pragma once

#include <windows.h>

#include <cstddef>

namespace crg {

	struct CompositionRate {
		bool valid = false;
		unsigned int composeNumerator = 0;
		unsigned int composeDenominator = 0;
		unsigned int refreshNumerator = 0;
		unsigned int refreshDenominator = 0;

		[[nodiscard]] double ComposeHz() const;
		[[nodiscard]] double RefreshHz() const;
		[[nodiscard]] bool SameAs(const CompositionRate& other) const;
	};

	// Refresh rate of one display, as its display path reports it.
	struct RefreshRate {
		bool valid = false;
		unsigned int numerator = 0;
		unsigned int denominator = 0;

		[[nodiscard]] double Hz() const;
		// True for the 1000/1001 family (23.976, 29.970, 47.952, 59.940 Hz, ...).
		// Only these rates can fall back to the integer composition rate the
		// guard exists to prevent; at 48 or 50 Hz there is nothing to protect.
		[[nodiscard]] bool IsFractionalNtsc() const;
	};

	// Unlike DwmGetCompositionTimingInfo, this works for any monitor, not only
	// the primary one. It enumerates the display configuration, so callers
	// cache the result and query again after WM_DISPLAYCHANGE.
	RefreshRate QueryMonitorRefreshRate(HMONITOR monitor);

	// DWM reports timing for the primary display only; since Windows 8.1 a
	// per-window query is no longer supported.
	CompositionRate QueryCompositionRate();
	void FormatCompositionRate(const CompositionRate& rate, wchar_t* buffer, size_t capacity);

} // namespace crg
