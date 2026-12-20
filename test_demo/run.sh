#!/usr/bin/env bash
set -euo pipefail

usage() {
  echo "usage: bash run.sh [all|manual|build|blur2012|schedule2013|lowering|mullapudi2016|adams2019|gradient]"
  echo "all runs the six lessons in reading order. manual skips both autoschedulers. build only compiles."
}

mode=${1:-all}
if (( $# > 1 )); then usage >&2; exit 2; fi
case "$mode" in
  -h|--help) usage; exit 0 ;;
  all|manual|build|blur2012|schedule2013|lowering|mullapudi2016|adams2019|gradient) ;;
  *) usage >&2; exit 2 ;;
esac

demo_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(git -C "$demo_dir" rev-parse --show-toplevel 2>/dev/null || dirname "$demo_dir")
if [[ -n "${HALIDE_BUILD_DIR:-}" ]]; then
  include_dir=$(realpath -m "${HALIDE_INCLUDE_DIR:-$HALIDE_BUILD_DIR/include}")
  library_dir=$(realpath -m "${HALIDE_LIBRARY_DIR:-$HALIDE_BUILD_DIR/src}")
else
  include_dir=$(realpath -m "${HALIDE_INCLUDE_DIR:-/usr/local/include}")
  library_dir=$(realpath -m "${HALIDE_LIBRARY_DIR:-/usr/local/lib}")
fi
if [[ ! -f "$include_dir/Halide.h" || ! -f "$library_dir/libHalide.so" ]]; then
  echo "Missing $include_dir/Halide.h or $library_dir/libHalide.so." >&2
  echo "Set HALIDE_BUILD_DIR (containing include/Halide.h and src/libHalide.so) or HALIDE_INCLUDE_DIR and HALIDE_LIBRARY_DIR." >&2
  exit 2
fi

plugin_path() {
  local name=$1 override=$2 path
  path=${!override:-}
  if [[ -z "$path" ]]; then
    path="$library_dir/autoschedulers/$name/libautoschedule_$name.so"
    if [[ ! -f "$path" ]]; then path="$library_dir/libautoschedule_$name.so"; fi
  fi
  if [[ ! -f "$path" ]]; then
    echo "Missing $name plugin. Set $override or use 'bash run.sh manual'." >&2
    return 2
  fi
  realpath "$path"
}

if [[ "$mode" == all || "$mode" == mullapudi2016 ]]; then
  mullapudi_plugin=$(plugin_path mullapudi2016 MULLAPUDI2016_PLUGIN)
fi
if [[ "$mode" == all || "$mode" == adams2019 ]]; then
  adams_plugin=$(plugin_path adams2019 ADAMS2019_PLUGIN)
fi

tmp_root=${OPENISP_TMPDIR:-"$repo_root/tmp"}
mkdir -p "$tmp_root"
out_dir=$(mktemp -d "$tmp_root/halide-test-demo-XXXXXX")
echo "Outputs: $out_dir"
export TMPDIR="$out_dir"
cd "$out_dir"
"${CXX:-c++}" -std=c++17 -O2 "$demo_dir/halide_demo.cpp" \
  -I"$include_dir" -L"$library_dir" -Wl,-rpath,"$library_dir" -lHalide -o halide_demo

case "$mode" in
  build) exit 0 ;;
  all) lessons=(blur2012 schedule2013 lowering mullapudi2016 adams2019 gradient) ;;
  manual) lessons=(blur2012 schedule2013 lowering gradient) ;;
  *) lessons=("$mode") ;;
esac

for lesson in "${lessons[@]}"; do
  case "$lesson" in
    mullapudi2016) ./halide_demo "$lesson" "$mullapudi_plugin" ;;
    adams2019) ./halide_demo "$lesson" "$adams_plugin" ;;
    *) ./halide_demo "$lesson" ;;
  esac
done
