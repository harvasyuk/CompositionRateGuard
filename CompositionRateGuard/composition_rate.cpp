#include "composition_rate.h"

#include <windows.h>
#include <dwmapi.h>

#include <cmath>
#include <cstdio>
#include <cwchar>
#include <vector>

namespace crg {
	namespace {

		double RatioToHz(unsigned int numerator, unsigned int denominator) {
			return denominator != 0
				? static_cast<double>(numerator) / static_cast<double>(denominator)
				: 0.0;
		}

	} // namespace

	double CompositionRate::ComposeHz() const {
		return RatioToHz(composeNumerator, composeDenominator);
	}

	double CompositionRate::RefreshHz() const {
		return RatioToHz(refreshNumerator, refreshDenominator);
	}

	bool CompositionRate::SameAs(const CompositionRate& other) const {
		if (valid != other.valid) {
			return false;
		}
		// Compare ratios exactly so equivalent fractions such as 48000/1001 and
		// 96000/2002 are not reported as a change.
		return static_cast<unsigned long long>(composeNumerator) * other.composeDenominator ==
			static_cast<unsigned long long>(other.composeNumerator) * composeDenominator &&
			static_cast<unsigned long long>(refreshNumerator) * other.refreshDenominator ==
			static_cast<unsigned long long>(other.refreshNumerator) * refreshDenominator;
	}

	double RefreshRate::Hz() const {
		return RatioToHz(numerator, denominator);
	}

	bool RefreshRate::IsFractionalNtsc() const {
		const double hz = Hz();
		if (!valid || hz < 1.0) {
			return false;
		}
		// A 1000/1001 rate times 1.001 is a whole number. The 0.01% tolerance
		// accepts the rounding of real display timings, such as 47.95204 Hz, but
		// rejects every integer rate, which is 0.1% away from the nearest
		// fractional one.
		const double base = hz * 1.001;
		const double nearest = std::round(base);
		return nearest >= 1.0 && std::abs(base - nearest) <= nearest * 1e-4;
	}

	RefreshRate QueryMonitorRefreshRate(HMONITOR monitor) {
		MONITORINFOEXW monitorInfo{};
		monitorInfo.cbSize = sizeof(monitorInfo);
		if (monitor == nullptr || !GetMonitorInfoW(monitor, &monitorInfo)) {
			return {};
		}

		std::vector<DISPLAYCONFIG_PATH_INFO> paths;
		std::vector<DISPLAYCONFIG_MODE_INFO> modes;
		LONG result = ERROR_SUCCESS;
		do {
			UINT32 pathCount = 0;
			UINT32 modeCount = 0;
			if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) {
				return {};
			}
			paths.resize(pathCount);
			modes.resize(modeCount);
			result = QueryDisplayConfig(
				QDC_ONLY_ACTIVE_PATHS,
				&pathCount, paths.data(),
				&modeCount, modes.data(),
				nullptr);
			paths.resize(pathCount);
			modes.resize(modeCount);
			// The topology can change between the two calls; then ask again.
		} while (result == ERROR_INSUFFICIENT_BUFFER);
		if (result != ERROR_SUCCESS) {
			return {};
		}

		for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
			DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
			source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
			source.header.size = sizeof(source);
			source.header.adapterId = path.sourceInfo.adapterId;
			source.header.id = path.sourceInfo.id;
			if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
				_wcsicmp(source.viewGdiDeviceName, monitorInfo.szDevice) != 0) {
				continue;
			}

			// Prefer the signal timing actually sent to the display; the path's
			// refresh rate is the requested rate and can be less precise.
			const UINT32 modeIndex = path.targetInfo.modeInfoIdx;
			if (modeIndex != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && modeIndex < modes.size() &&
				modes[modeIndex].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
				const DISPLAYCONFIG_RATIONAL& vsync =
					modes[modeIndex].targetMode.targetVideoSignalInfo.vSyncFreq;
				if (vsync.Numerator != 0 && vsync.Denominator != 0) {
					return RefreshRate{ true, vsync.Numerator, vsync.Denominator };
				}
			}

			const DISPLAYCONFIG_RATIONAL& refresh = path.targetInfo.refreshRate;
			if (refresh.Numerator != 0 && refresh.Denominator != 0) {
				return RefreshRate{ true, refresh.Numerator, refresh.Denominator };
			}
		}
		return {};
	}

	CompositionRate QueryCompositionRate() {
		DWM_TIMING_INFO info{};
		info.cbSize = sizeof(info);

		CompositionRate rate;
		if (FAILED(DwmGetCompositionTimingInfo(nullptr, &info)) ||
			info.rateCompose.uiDenominator == 0 ||
			info.rateRefresh.uiDenominator == 0) {
			return rate;
		}

		rate.valid = true;
		rate.composeNumerator = info.rateCompose.uiNumerator;
		rate.composeDenominator = info.rateCompose.uiDenominator;
		rate.refreshNumerator = info.rateRefresh.uiNumerator;
		rate.refreshDenominator = info.rateRefresh.uiDenominator;
		return rate;
	}

	void FormatCompositionRate(const CompositionRate& rate, wchar_t* buffer, size_t capacity) {
		if (!rate.valid) {
			_snwprintf_s(buffer, capacity, _TRUNCATE, L"Composition rate: unavailable");
			return;
		}
		_snwprintf_s(buffer, capacity, _TRUNCATE,
			L"Composition rate: %.3f Hz (refresh %.3f Hz)",
			rate.ComposeHz(), rate.RefreshHz());
	}

} // namespace crg
