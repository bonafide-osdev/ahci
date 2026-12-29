#!/bin/sh
# SPDX-FileCopyrightText: 2026 Scott Parlane
# SPDX-License-Identifier: GPL-3.0-only
# go.sh INCLUDE WORK [SEED [SECONDS]]: build the test, and run it. It's for Linux. INCLUDE is lib's
# include directory, and WORK is where to put the program
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$2/include/sys" "$2/include/extra"
# (not all of lib's: the rest is Linux's)
cp "$here"/shim/sys/*.h "$1/sys/cap.h" "$2/include/sys/"
cp "$1/extra/dma.h" "$1/extra/threads.h" "$2/include/extra/"
cp -r "$1/vfs" "$1/devmgr" "$2/include/"
gcc -std=gnu99 -O1 -g -Wall -Wextra -Wshadow -Werror -fsanitize=address,undefined -DAHCI_PRETEND -Dmain=driver_main \
	-I"$2/include" -I"$here/.." -c "$here/../main.c" -o "$2/main.o"
gcc -std=gnu11 -O1 -g -Wall -Wextra -Wshadow -Werror -fsanitize=address,undefined -DAHCI_PRETEND -pthread \
	-I"$2/include" -I"$here/.." -o "$2/test" "$here/test.c" "$here/pretend.c" "$2/main.o" \
	"$here/../controller.c" "$here/../port.c" "$here/../requests.c" "$here/../disk.c" "$here/../cd.c"
"$2/test" "${3:-1}" "${4:-30}"
