// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define NOMMNOSOUND

#include "F4SE/F4SE.h"
#include "RE/Fallout.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/msvc_sink.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <queue>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <xbyak/xbyak.h>

namespace logger = F4SE::log;

using namespace std::literals;

#define DLLEXPORT __declspec(dllexport)

namespace util
{
	template <class Fn>
	class scope_exit final
	{
	public:
		explicit scope_exit(Fn&& a_fn) noexcept : fn_(std::forward<Fn>(a_fn)) {}
		~scope_exit() noexcept { fn_(); }

		scope_exit(const scope_exit&) = delete;
		scope_exit& operator=(const scope_exit&) = delete;

	private:
		Fn fn_;
	};

	template <class Fn>
	scope_exit(Fn&&) -> scope_exit<Fn>;

	inline bool verify_bytes(std::uintptr_t a_address, std::span<const std::uint8_t> a_expected) noexcept
	{
		return std::memcmp(reinterpret_cast<const void*>(a_address), a_expected.data(), a_expected.size()) == 0;
	}

	inline void verify_call_instruction(std::uintptr_t a_address, std::string_view a_name)
	{
		constexpr std::uint8_t kCallRel32 = 0xE8;
		const auto opcode = *reinterpret_cast<const std::uint8_t*>(a_address);
		if (opcode != kCallRel32) {
			F4SE::stl::report_and_fail(std::format(
				"[OpenPapyrusF4] Expected CALL (0xE8) at {} (0x{:X}), found 0x{:02X} on Fallout 4 v{}.",
				a_name, a_address, opcode, REL::Module::get().version().string(".")));
		}
	}
}
