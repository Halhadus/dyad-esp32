#!/usr/bin/env bash
# Source this file in bash or zsh to activate the dyad workspace environment:
#   source ./setup_workspace.sh

if [ -n "${ZSH_VERSION:-}" ]; then
    setopt local_options null_glob
    _dyad_src="${(%):-%x}"
elif [ -n "${BASH_VERSION:-}" ]; then
    _dyad_src="${BASH_SOURCE[0]}"
else
    _dyad_src="$0"
fi

_dyad_root="$(cd "$(dirname "$_dyad_src")" && pwd)"
export DYAD_ROOT="$_dyad_root"
export DYAD_WORKSPACE="${DYAD_WORKSPACE:-$_dyad_root/workspace}"
_dyad_tools="${DYAD_TOOLS_PATH:-$DYAD_WORKSPACE/deps/toolchains}"

_dyad_add_path() {
    case ":$PATH:" in
        *":$1:"*) ;;
        *) [ -d "$1" ] && export PATH="$1:$PATH" ;;
    esac
}

_dyad_venv=""
for _cand in "${DYAD_PYTHON_ENV:-}" "$DYAD_WORKSPACE/env/python" "${ESP_VENV:-}" "$HOME/tools/esp-venv"; do
    if [ -n "$_cand" ] && [ -f "$_cand/bin/activate" ]; then
        _dyad_venv="$_cand"
        break
    fi
done
if [ -n "$_dyad_venv" ]; then
    # shellcheck disable=SC1090
    source "$_dyad_venv/bin/activate"
fi

for _d in "$_dyad_tools"/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin "$HOME/tools/xtensa-esp-elf/bin"; do
    [ -d "$_d" ] && _dyad_add_path "$_d"
done
for _d in "$_dyad_tools"/tools/qemu-xtensa/*/qemu/bin "$HOME/tools/qemu/bin"; do
    [ -d "$_d" ] && _dyad_add_path "$_d"
done

if [ -z "${DYAD_PORT:-}" ]; then
    for _p in /dev/ttyACM* /dev/ttyUSB*; do
        if [ -e "$_p" ]; then
            export DYAD_PORT="$_p"
            break
        fi
    done
fi

_dyad_esptool="MISSING"
if _dyad_et_out="$(python3 -m esptool version 2>/dev/null)"; then
    _dyad_esptool="${_dyad_et_out%%$'\n'*}"
fi

echo "dyad workspace: $DYAD_WORKSPACE"
echo "  tools:   $_dyad_tools"
echo "  python3: $(command -v python3 || echo MISSING)"
echo "  gcc:     $(command -v xtensa-esp32s3-elf-gcc || echo MISSING)"
echo "  esptool: $_dyad_esptool"
echo "  qemu:    $(command -v qemu-system-xtensa || echo MISSING)"
echo "  picocom: $(command -v picocom || echo MISSING)"
echo "  port:    ${DYAD_PORT:-none detected}"

unset _dyad_src _dyad_root _dyad_tools _dyad_venv _cand _d _p _dyad_esptool _dyad_et_out
unset -f _dyad_add_path
