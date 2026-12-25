#!/bin/sh
# All build products and Python dependencies stay in the source directory.
set -eu
cd "$(dirname "$0")/.."
if [ ! -x .venv/bin/python ]; then
    if [ -z "${PYTHON:-}" ] && command -v python3.12 >/dev/null; then
        PYTHON=python3.12
    fi
    "${PYTHON:-python3}" -m venv .venv
fi
export PATH="$PWD/.venv/bin:$PATH"
python -c 'import sys; sys.exit(sys.version_info < (3, 11))' 2>/dev/null || {
    echo 'The demo needs a Python 3.11+ virtual environment in .venv.' >&2
    exit 1
}
if ! python -c 'import sys, websockets; sys.exit(not 14 <= int(websockets.__version__.split(".")[0]) < 17)' 2>/dev/null; then
    python -m pip install 'websockets>=14,<17'
fi
if [ ! -f .rtc/dist/include/rtc/rtc.h ] ||
   { [ ! -e .rtc/dist/lib/libdatachannel.dylib ] && [ ! -e .rtc/dist/lib/libdatachannel.so ]; }; then
    if ! cmake --version 2>/dev/null | grep -q '^cmake version 3\.'; then
        python -m pip install 'cmake>=3.18,<4'
    fi
    make rtc-deps
fi
make -j"${JOBS:-4}" MACFUSE=0 rtc
exec python tools/demo.py
