// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace Config
{
	struct Settings
	{
		bool errorSkipFormat{ true };
		bool noStackDumps{ true };
		bool diagnostics{ false };
	};

	inline Settings& Get() noexcept
	{
		static Settings instance{};
		return instance;
	}

	namespace detail
	{
		inline std::string Trim(std::string_view a_sv)
		{
			std::size_t start = 0;
			while (start < a_sv.size() && std::isspace(static_cast<unsigned char>(a_sv[start]))) {
				++start;
			}
			std::size_t end = a_sv.size();
			while (end > start && std::isspace(static_cast<unsigned char>(a_sv[end - 1]))) {
				--end;
			}
			return std::string(a_sv.substr(start, end - start));
		}

		inline std::string ToLower(std::string a_str)
		{
			std::ranges::transform(a_str, a_str.begin(), [](unsigned char c) {
				return static_cast<char>(std::tolower(c));
			});
			return a_str;
		}

		inline bool ParseBool(std::string_view a_val, bool a_fallback)
		{
			const auto lower = ToLower(Trim(a_val));
			if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
				return true;
			}
			if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
				return false;
			}
			return a_fallback;
		}
	}

	inline void Load()
	{
		auto& s = Get();
		s = Settings{};

		const std::filesystem::path iniPath{ "Data/F4SE/Plugins/OpenPapyrusF4.ini" };
		std::error_code             ec;
		if (!std::filesystem::is_regular_file(iniPath, ec)) {
			logger::info("Config: OpenPapyrusF4.ini not found; using defaults (bErrorSkipFormat={}, bNoStackDumps={}, bDiagnostics={})"sv,
				s.errorSkipFormat, s.noStackDumps, s.diagnostics);
			return;
		}

		std::ifstream in(iniPath);
		if (!in.is_open()) {
			logger::warn("Config: failed to open OpenPapyrusF4.ini; using defaults"sv);
			return;
		}

		std::string line;
		while (std::getline(in, line)) {
			if (const auto semi = line.find_first_of(";#"); semi != std::string::npos) {
				line.resize(semi);
			}
			const auto trimmed = detail::Trim(line);
			if (trimmed.empty() || trimmed.front() == '[') {
				continue;
			}
			const auto eq = trimmed.find('=');
			if (eq == std::string::npos) {
				continue;
			}
			const auto key = detail::ToLower(detail::Trim(std::string_view{ trimmed }.substr(0, eq)));
			const auto val = std::string_view{ trimmed }.substr(eq + 1);

			if (key == "berrorskipformat" || key == "errorskipformat") {
				s.errorSkipFormat = detail::ParseBool(val, s.errorSkipFormat);
			} else if (key == "bnostackdumps" || key == "nostackdumps") {
				s.noStackDumps = detail::ParseBool(val, s.noStackDumps);
			} else if (key == "bdiagnostics" || key == "diagnostics") {
				s.diagnostics = detail::ParseBool(val, s.diagnostics);
			}
		}

		logger::info("Config: loaded OpenPapyrusF4.ini (bErrorSkipFormat={}, bNoStackDumps={}, bDiagnostics={})"sv,
			s.errorSkipFormat, s.noStackDumps, s.diagnostics);
	}
}
