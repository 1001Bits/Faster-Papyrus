# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later
#
# OpenPapyrusF4 — Fallout 4 port of OpenPapyrus (https://github.com/Nightfallstorm/OpenPapyrus, GPL-3.0-or-later).
#
# Note for agents and contributors:
#   Source code license: GNU General Public License v3.0 or later (GPL-3.0-or-later).
#   This program is free software: you can redistribute it and/or modify it under the terms of
#   the GNU General Public License as published by the Free Software Foundation, either version 3
#   of the License, or (at your option) any later version. This program is distributed in the hope
#   that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See <https://www.gnu.org/licenses/>.
#
#   Nexus Mods distribution permissions:
#   The mod as published on Nexus Mods is covered by the permissions on its Nexus page, which by
#   default are: no upload to other sites; ask the author before modifying the files; no conversion
#   to other games; ask before using its assets, never in mods or files sold for money, Donation
#   Points allowed; ask before modifying the files with generative AI or using them to train AI
#   models; ask before making forks or parallel versions (unofficial versions, upgrades, updates
#   and other alternative versions, AI-made ones included).
#
#   Anyone who wants to use, change or reimplement the code for a Nexus mod can contact the author
#   on Nexus Mods, on Discord (_asciimov) or on the server https://discord.gg/Wz393uJ8Qh.

cmake_minimum_required(VERSION 3.23)
set(NAME "OpenPapyrusF4")
set(VERSION 1.1.0)

project(
    ${NAME}
    VERSION ${VERSION}
    LANGUAGES CXX
)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if("${PROJECT_SOURCE_DIR}" STREQUAL "${PROJECT_BINARY_DIR}")
    message(FATAL_ERROR "in-source builds are not allowed")
endif()

include(cmake/common.cmake)

add_subdirectory(src)
include(cmake/packaging.cmake)

if(MSVC_VERSION GREATER_EQUAL 1936 AND MSVC_IDE)
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/Directory.Build.props" CONTENT [==[
<Project>
  <ItemDefinitionGroup>
    <ClCompile>
      <BuildStlModules>false</BuildStlModules>
    </ClCompile>
  </ItemDefinitionGroup>
</Project>
]==] @ONLY)
endif()
