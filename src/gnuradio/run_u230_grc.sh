#!/usr/bin/env bash
set -euo pipefail

module_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
project_dir=$(cd -- "$module_dir/../.." && pwd)
build_dir=${IQTAXI_BUILD_DIR:-"$project_dir/build/u230-grc"}
build_dir=$(realpath -m -- "$build_dir")
cache="$build_dir/CMakeCache.txt"
if [[ ${1:-} == -- ]]; then
    shift
    if [[ $# == 0 ]]; then
        printf 'Usage: %s -- command [args...]\n' "$0" >&2
        exit 2
    fi
else
    set -- gnuradio-companion "$@"
fi

if [[ ! -f "$cache" ]]; then
    printf 'Configure the IQTAXI build first in %s\n' "$build_dir" >&2
    exit 1
fi
ant_pcie_library=$(sed -n 's/^ANT_PCIE_LIBRARY:FILEPATH=//p' "$cache")
if [[ ! -f "$ant_pcie_library" ]]; then
    printf 'The U230 build does not name an available ANT_PCIE_LIBRARY\n' >&2
    exit 1
fi
export LD_LIBRARY_PATH="$(dirname -- "$ant_pcie_library"):$build_dir/src/driver:$build_dir/src/core:$build_dir/src/gnuradio${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

if [[ ${1##*/} == gqrx ]]; then
    plugin="$build_dir/src/soapysdr/IQTAXI/libIQTAXI_U230.so"
    if [[ ! -f "$plugin" ]]; then
        printf 'Build the IQTAXI_U230 SoapySDR target for Gqrx in %s\n' "$build_dir" >&2
        exit 1
    fi
    plugin_dir="$build_dir/u230-soapy-plugins"
    mkdir -p -- "$plugin_dir"
    ln -sfn -- "$plugin" "$plugin_dir/libIQTAXI_U230.so"
    export SOAPY_SDR_PLUGIN_PATH="$plugin_dir${SOAPY_SDR_PLUGIN_PATH:+:$SOAPY_SDR_PLUGIN_PATH}"
    exec "$@"
fi

bindings="$build_dir/src/gnuradio"
python_overlay="$build_dir/u230-gr-python"
package="$python_overlay/iqtaxi"
mkdir -p -- "$package"
ln -sfn -- "$module_dir/python/iqtaxi/__init__.py" "$package/__init__.py"
ln -sfn -- "$module_dir/python/iqtaxi/u230_demo.py" "$package/u230_demo.py"
if [[ -f "$bindings/_iqtaxi_swig.so" && -f "$bindings/iqtaxi_swig.py" ]]; then
    ln -sfn -- "$bindings/_iqtaxi_swig.so" "$package/_iqtaxi_swig.so"
    ln -sfn -- "$bindings/iqtaxi_swig.py" "$package/iqtaxi_swig.py"
else
    shopt -s nullglob
    modules=("$bindings"/iqtaxi_python*.so)
    if [[ ${#modules[@]} -ne 1 ]]; then
        printf 'Build the IQTAXI GNU Radio bindings first in %s\n' "$build_dir" >&2
        exit 1
    fi
    ln -sfn -- "${modules[0]}" "$package/${modules[0]##*/}"
fi
# GNU Radio is a regular Python package. Extend its search path for GRC
# and for the Python interpreter GRC launches to execute a generated flow.
cat > "$python_overlay/sitecustomize.py" <<'PYTHON'
from pathlib import Path
import gnuradio

gnuradio.__path__.insert(0, str(Path(__file__).resolve().parent))
PYTHON
export PYTHONPATH="$python_overlay${PYTHONPATH:+:$PYTHONPATH}"

case "${1##*/}" in
    gnuradio-companion|grcc)
        # GRC 3.8 loads global block paths after GRC_BLOCKS_PATH.
        python=$(sed -n 's/^PYTHON_EXECUTABLE:FILEPATH=//p' "$cache")
        stock_blocks=$("${python:-/usr/bin/python3}" -c 'from gnuradio import gr; print(gr.prefs().get_string("grc", "global_blocks_path", ""))')
        export GR_CONF_GRC_GLOBAL_BLOCKS_PATH="${stock_blocks:+$stock_blocks:}$module_dir/grc"
        ;;
esac
exec "$@"
