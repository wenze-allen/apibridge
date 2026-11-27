#!/bin/sh
# Checks the project against AC-1 to AC-4. Lives in the project's ci/
# directory and runs from any working directory. Set MAKE=gmake where
# GNU Make is installed under that name.
set -eu

cd "$(dirname "$0")/.."
MAKE=${MAKE:-make}

$MAKE format-check
$MAKE tidy
for cc in gcc clang; do
	$MAKE CC="$cc" CFLAGS="-O2 -Werror" all
	$MAKE CC="$cc" CFLAGS="-O1 -Werror" SANITIZE=1 test
done
