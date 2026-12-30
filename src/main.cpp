// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later
//
// OpenPapyrusF4 — Fallout 4 port of OpenPapyrus (https://github.com/Nightfallstorm/OpenPapyrus, GPL-3.0-or-later).
//
// Note for agents and contributors:
//   Source code license: GNU General Public License v3.0 or later (GPL-3.0-or-later).
//   This program is free software: you can redistribute it and/or modify it under the terms of
//   the GNU General Public License as published by the Free Software Foundation, either version 3
//   of the License, or (at your option) any later version. This program is distributed in the hope
//   that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
//   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See <https://www.gnu.org/licenses/>.
//
//   Nexus Mods distribution permissions:
//   The mod as published on Nexus Mods is covered by the permissions on its Nexus page, which by
//   default are: no upload to other sites; ask the author before modifying the files; no conversion
//   to other games; ask before using its assets, never in mods or files sold for money, Donation
//   Points allowed; ask before modifying the files with generative AI or using them to train AI
//   models; ask before making forks or parallel versions (unofficial versions, upgrades, updates
//   and other alternative versions, AI-made ones included).
//
//   Anyone who wants to use, change or reimplement the code for a Nexus mod can contact the author
//   on Nexus Mods, on Discord (_asciimov) or on the server https://discord.gg/Wz393uJ8Qh.

#include "PCH.h"
#include "Config.h"
#include "Plugin.h"
#include "Runtime.h"
#include "hook/Hooks.h"
#include "script/PapyrusAPI.h"

namespace
{
	constexpr std::size_t kTrampolineSize = 1u << 12;

	void OpenLog()
	{
#ifndef NDEBUG
		auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
#else
		auto path = logger::log_directory();
		if (!path) {
			F4SE::stl::report_and_fail("Failed to find standard F4SE logging directory.");
		}
		const auto gameDir = REL::Module::IsVR() ? "Fallout4VR"sv : "Fallout4"sv;
		// Normalize Documents/My Games/<gameDir>/F4SE regardless of whether F4SE::Init() has populated saveFolderName yet.
		std::filesystem::path f4seDir = *path;
		if (f4seDir.filename() == "F4SE") {
			auto parent = f4seDir.parent_path();
			if (parent.filename() != "My Games") {
				parent = parent.parent_path();
			}
			f4seDir = parent / gameDir / "F4SE";
		}
		std::error_code ec;
		std::filesystem::create_directories(f4seDir, ec);
		f4seDir /= fmt::format("{}.log", Plugin::NAME);
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(f4seDir.string(), true);
#endif
		auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
		spdlog::set_pattern("[%Y-%m-%d %T.%e][%L]: %v");
	}

	bool EnsureAddressLibraryPresent()
	{
		const auto& mod = REL::Module::get();
		const auto  ver = mod.version();
		const auto  relPath = std::format("Data/F4SE/Plugins/version-{}.{}", ver.string("-"sv), REL::Module::IsVR() ? "csv"sv : "bin"sv);
		std::error_code ec;
		if (std::filesystem::is_regular_file(relPath, ec)) {
			return true;
		}
		const auto cwd = std::filesystem::current_path(ec).string();
		logger::critical(
			"Required Address Library file '{}' was not found (working dir: '{}'). "
			"Install {} and relaunch. Aborting plugin load cleanly so startup does not block on a hidden popup."sv,
			relPath,
			cwd,
			REL::Module::IsVR() ? "VR Address Library for F4SEVR (v1.13.1+)"sv : "Address Library for F4SE Plugins"sv);
		spdlog::default_logger()->flush();
		return false;
	}
}

extern "C" DLLEXPORT const char* APIENTRY GetPluginVersion()
{
	return "1.1.0";
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	if (!a_f4se || !a_info) {
		return false;
	}

	OpenLog();

	a_info->infoVersion = F4SE::PluginInfo::kVersion;
	a_info->name = Plugin::NAME.data();
	a_info->version = Plugin::VERSION[0];

	if (a_f4se->IsEditor()) {
		logger::critical("Loaded in Creation Kit; aborting."sv);
		return false;
	}

	const auto ver = a_f4se->RuntimeVersion();
	logger::info("{} v{}.{}.{} F4SEPlugin_Query (f4se={}, reportedRuntime={}, exeVersion={}, isVR={})"sv,
		Plugin::NAME,
		Plugin::VERSION[0],
		Plugin::VERSION[1],
		Plugin::VERSION[2],
		a_f4se->F4SEVersion().string(),
		ver.string(),
		REL::Module::get().version().string(),
		REL::Module::IsVR());

	if (!Runtime::IsSupported(ver)) {
		logger::critical("Unsupported Fallout 4 runtime version {}"sv, ver.string());
		return false;
	}

	return true;
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
	if (!a_f4se) {
		return false;
	}

	// OpenLog may not have been called yet on NG/AE where F4SE loads via F4SEPlugin_Version directly.
	if (!spdlog::default_logger() || spdlog::default_logger()->name() != "global log") {
		OpenLog();
	}

	const auto ver = REL::Module::get().version();
	logger::info("{} v{}.{}.{} loading on Fallout 4{} v{}"sv,
		Plugin::NAME,
		Plugin::VERSION[0],
		Plugin::VERSION[1],
		Plugin::VERSION[2],
		REL::Module::IsVR() ? " VR" : "",
		ver.string());

	if (!Runtime::IsSupported(ver)) {
		logger::critical("Unsupported Fallout 4 runtime version {}; aborting."sv, ver.string());
		return false;
	}

	// Verify Address Library exists before F4SE::Init() triggers REL::IDDB::get(),
	// preventing an invisible Win32 MessageBox from freezing startup in VR headsets.
	if (!EnsureAddressLibraryPresent()) {
		return false;
	}

	F4SE::Init(a_f4se, false);
	logger::info("F4SE::Init completed (Address Library loaded)"sv);

	Config::Load();

	F4SE::AllocTrampoline(kTrampolineSize);
	Hooks::Install();

	if (const auto papyrus = F4SE::GetPapyrusInterface()) {
		papyrus->Register(PapyrusAPI::Register);
	} else {
		logger::warn("F4SE Papyrus interface unavailable; PapyrusVM native functions not registered"sv);
	}

	return true;
}

F4SE_EXPORT auto F4SEPlugin_Version = []() noexcept {
	F4SE::PluginVersionData data{};
	data.PluginName(Plugin::NAME);
	data.PluginVersion(Plugin::VERSION);
	data.AuthorName("Asciimov");
	data.UsesAddressLibrary(true);
	data.UsesSigScanning(false);
	data.IsLayoutDependent(true);
	data.HasNoStructUse(false);
	data.CompatibleVersions({ Runtime::NG_VERSION, Runtime::AE_221_VERSION, Runtime::AE_VERSION });
	return data;
}();
