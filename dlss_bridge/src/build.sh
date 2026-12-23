#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Needs MinGW-w64 (g++, objdump) and Python in PATH, plus:
#   STREAMLINE_INCLUDE  "include" folder of the Streamline SDK 2.14.16
#   VULKAN_INCLUDE      "include" folder of Vulkan-Headers
set -e
cd "$(dirname "$0")"
: "${STREAMLINE_INCLUDE:?}" "${VULKAN_INCLUDE:?}"
FLAGS="-std=c++20 -O2 -Wall -Wextra -Wno-cast-function-type -Wno-missing-field-initializers"
mkdir -p out
OBJDUMP="$(command -v objdump)"
command -v cygpath > /dev/null && OBJDUMP="$(cygpath -w "$OBJDUMP")"
python -I gen_exports.py "$OBJDUMP" vulkan-1.dll out/exports.S vkGetInstanceProcAddr
python -I gen_exports.py "$OBJDUMP" version.dll out/version.S
g++ $FLAGS -isystem "$STREAMLINE_INCLUDE" -isystem "$VULKAN_INCLUDE" -shared -static -s -o out/vulkan-1.dll bridge.cpp out/exports.S -lgdi32
g++ $FLAGS -shared -static -s -o out/version.dll reserve.cpp out/version.S
