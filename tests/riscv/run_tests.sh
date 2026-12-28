#!/bin/sh
# Run the RISC-V nd100x under QEMU.
#
#   tests/riscv/run_tests.sh         program start, options, console, FPP (short)
#   tests/riscv/run_tests.sh boot    boot SINTRAN from images/ and log in (minutes)
#
# Normally started by `make riscv-test` / `make riscv-test-boot`, inside the image
# made from docker/riscv/Dockerfile, which has QEMU and the compiler's C library.
#
# QEMU user mode runs the one RISC-V program on this machine's Linux kernel, so no
# RISC-V Linux image is needed. It checks the compiled code and the musl library.
# It does not check the Duo's own kernel, its 64 MB of memory or its speed.
#
# The tests are the ordinary Python ones in tests/. They take the emulator's path
# from ND100X_EXE, and get a small script that starts nd100x through QEMU.
#
# Environment:
#   RISCV_BIN         binary to test (default build_riscv/bin/nd100x)
#   MILKV_HOST_TOOLS  compiler root; its sysroot has the musl loader and libc.so
set -eu

cd "$(dirname "$0")/../.."
root=$(pwd)

bin=${RISCV_BIN:-$root/build_riscv/bin/nd100x}
sysroot=${MILKV_HOST_TOOLS:?not set; use make riscv-test}/gcc/riscv64-linux-musl-x86_64/sysroot

[ -f "$bin" ] || { echo "No RISC-V binary at $bin - run 'make riscv' first."; exit 1; }
file "$bin"
file "$bin" | grep -q 'RISC-V' || { echo "Not a RISC-V binary."; exit 1; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# thead-c906 is the processor core in the Duo: an instruction it does not have
# stops the test here instead of on the board.
cat > "$tmp/nd100x" <<EOF
#!/bin/sh
exec qemu-riscv64 -cpu thead-c906 -L "$sysroot" "$bin" "\$@"
EOF
chmod +x "$tmp/nd100x"

export ND100X_EXE="$tmp/nd100x"
export PYTHONDONTWRITEBYTECODE=1

"$ND100X_EXE" --version

if [ "${1:-}" = boot ]; then
    python3 tests/riscv/boot_sintran.py
    exit
fi

failed=
run() {
    name=$1
    shift
    echo "== $name"
    "$@" || failed="$failed $name"
}
run boot_types   python3 tests/test_boot_types.py
run cli_over_ini python3 tests/test_cli_over_ini.py
run console_lf   python3 tests/test_console_lf.py
run telnet_console python3 tests/test_telnet_console.py
run fpp32_instr  python3 tests/test_fpp32_instr.py "$ND100X_EXE"

[ -z "$failed" ] || { echo "RISC-V tests FAILED:$failed"; exit 1; }
echo "RISC-V tests passed."
