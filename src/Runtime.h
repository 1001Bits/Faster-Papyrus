// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Runtime
{
	inline constexpr REL::Version OG_VERSION{ 1, 10, 163, 0 };
	inline constexpr REL::Version NG_VERSION{ 1, 10, 984, 0 };
	inline constexpr REL::Version AE_VERSION{ 1, 11, 240, 0 };
	// 1.11.221 runs the same script engine code as 1.11.240 (same functions, offsets and vtable slots).
	inline constexpr REL::Version AE_221_VERSION{ 1, 11, 221, 0 };
	inline constexpr REL::Version VR_VERSION{ 1, 2, 72, 0 };

	[[nodiscard]] inline bool IsAE() noexcept
	{
		return REL::Module::get().version() >= REL::Version{ 1, 11, 0, 0 };
	}

	[[nodiscard]] inline bool IsNGOrAE() noexcept
	{
		return REL::Module::IsNG();
	}

	[[nodiscard]] inline bool IsOGOrVR() noexcept
	{
		return !REL::Module::IsNG();
	}

	[[nodiscard]] inline bool IsSupported(const REL::Version& a_version) noexcept
	{
		if (REL::Module::IsVR()) {
			return a_version == F4SE::RUNTIME_LATEST_VR || a_version == F4SE::RUNTIME_1_10_138;
		}
		return a_version == OG_VERSION || a_version == NG_VERSION || a_version == AE_VERSION || a_version == AE_221_VERSION;
	}
}
