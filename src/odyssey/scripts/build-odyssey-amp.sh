#!/usr/bin/env bash

# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License.  You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied.  See the License for the specific language governing permissions and limitations under
# the License.
#

# Builds Connection Manager on its own, against an installed Postgres and without the yugabyte-db
# build. This is the build AMP uses. See src/odyssey/standalone/CMakeLists.txt for what it leaves
# out.

set -euo pipefail

readonly odyssey_dir=$( cd "${BASH_SOURCE[0]%/*}/.." && pwd )
readonly repo_root=$( cd "$odyssey_dir/../.." && pwd )

print_usage() {
  cat <<-EOT
Usage: ${0##*/} --pg-config <path> [<options>]
Options:
  --pg-config <path>
    pg_config of the Postgres install to build against. Default: pg_config from PATH.
  --build-dir <dir>
    Where to build. Default: build/odyssey-amp under the repository root.
  --build-type <type>
    release (default), debug, asan or tsan.
  -j <n>
    Number of parallel compile jobs. Default: the number of CPUs.
  -h, --help
    Show this help.
The binary is written to <build dir>/odyssey/sources/odyssey.
EOT
}

pg_config=pg_config
build_dir=$repo_root/build/odyssey-amp
build_type=release
jobs=$( nproc )

while [[ $# -gt 0 ]]; do
  case $1 in
    --pg-config) pg_config=$2; shift ;;
    --build-dir) build_dir=$2; shift ;;
    --build-type) build_type=$2; shift ;;
    -j) jobs=$2; shift ;;
    -h|--help) print_usage; exit 0 ;;
    *)
      echo "Unknown option: $1" >&2
      print_usage >&2
      exit 1
  esac
  shift
done

if ! "$pg_config" --version >/dev/null 2>&1; then
  echo "Cannot run '$pg_config'; pass --pg-config <path>" >&2
  exit 1
fi

cmake_args=(
  -S "$odyssey_dir/standalone"
  -B "$build_dir"
  "-DPG_CONFIG=$pg_config"
  "-DCMAKE_BUILD_TYPE=$build_type"
)
if command -v ninja >/dev/null; then
  cmake_args+=( -G Ninja )
fi

cmake "${cmake_args[@]}"
cmake --build "$build_dir" --target odyssey -j "$jobs"

echo "Built $build_dir/odyssey/sources/odyssey against $( "$pg_config" --version )"
