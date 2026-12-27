#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
test_bin=$(realpath "${1:?Common V2 media test}")
module=$(realpath "${2:?standalone Common V2 ELF}")
shift 2
bash "$(dirname "$0")/check-single-driver.sh" "$module"
"$test_bin" "$module" "$@"
