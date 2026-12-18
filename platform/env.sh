# Sourced from scripts/tgpu-linux.sh. Support a project-local Ubuntu toolchain.
if [[ -x "$out/host/usr/bin/riscv64-linux-gnu-gcc" ]]; then
    sdk="$out/host/usr"
    export PATH="$sdk/bin:$PATH"
    export SWIG_LIB="$sdk/share/swig4.0"
    export LD_LIBRARY_PATH="$sdk/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export LIBRARY_PATH="$sdk/lib/x86_64-linux-gnu${LIBRARY_PATH:+:$LIBRARY_PATH}"
    export PKG_CONFIG_PATH="$sdk/lib/x86_64-linux-gnu/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    export HOSTCFLAGS="-O2 -isystem $sdk/include -isystem $sdk/include/x86_64-linux-gnu"
    export HOSTLDFLAGS="-L$sdk/lib/x86_64-linux-gnu"
fi
export ARCH=riscv
export CROSS_COMPILE=${CROSS_COMPILE:-riscv64-linux-gnu-}
