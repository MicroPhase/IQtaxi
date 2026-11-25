#!/usr/bin/env bash
set -euo pipefail

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
project_dir=$(cd -- "${script_dir}/../.." && pwd)
export IQTAXI_BUILD_DIR=${IQTAXI_BUILD_DIR:-"${project_dir}/build/u230-uhd"}

if [[ $# -eq 0 ]]; then
    set -- uhd_usrp_probe --args "type=u230,addr=0,tx_mode=muted"
fi

exec bash "${script_dir}/run_m300_uhd.sh" "$@"
