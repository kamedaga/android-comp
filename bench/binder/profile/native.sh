make -C "$p/native" O="$out" L4DIR="$src"
make -C "$out" E=ipc_echo elfimage "MODULES_LIST=$p/native/modules.list" "MODULE_SEARCH_PATH=$kernel:$p/native"
cp "$out/images/l4re_ipc_echo.elf" "$work/raw.elf"
