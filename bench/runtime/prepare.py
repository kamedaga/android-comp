"""Generate a private Android boot configuration for the benchmark."""
from pathlib import Path
import shutil
import tarfile

root = Path(__file__).resolve().parents[2]
lua = (root / "boot/system.lua").read_text()


def insert(anchor, text):
    global lua
    if lua.count(anchor) != 1:
        raise ValueError("Unexpected boot configuration at " + anchor)
    lua = lua.replace(anchor, text + anchor)


insert("local config = {}", """
services[#services + 1] = {name = "bench", zygote = true, pid = 70, uid = 2000,
    label = "sm-app", target = "app_process64", memory = 1024, process = 32}
""")
insert("  caps.gpu_open =", """  if service.name == "bench" then
    caps.linux_archive = rom_file("framework.tar")
    return
  end
""")
insert('  for _, arg in ipairs({"/system/bin"', '''  if service.name == "bench" then
    table.remove(args, 1) -- -Xzygote
    for i, opt in ipairs(opts) do
      if opt == "--zygote-sockets" then table.remove(opts, i) break end
    end
    add("--env", "CLASSPATH=/system/framework/bench.jar")
    for _, arg in ipairs({"/system/bin", "Bench", "/system/lib64/libbench.so", "44000"}) do
      table.insert(args, arg)
    end
    return opts, args
  end
''')
Path("system.lua").write_text(lua)
# modules.pl selects art/framework.tar when it is newer than framework.tar.
Path("art").mkdir(exist_ok=True)
base = root / "build/system"
image = base / "art/framework.tar"
if image.stat().st_mtime <= (base / "framework.tar").stat().st_mtime:
    raise SystemExit("The ART image is stale. Run tools/prepare-art.py again.")
if not Path("framework.tar").exists():
    Path("framework.tar").symlink_to(base / "framework.tar")
shutil.copyfile(image, "art/framework.tar")
with tarfile.open("art/framework.tar", "a", format=tarfile.USTAR_FORMAT) as tf:
    tf.add("bench.jar", "system/framework/bench.jar")
    tf.add("libbench.so", "system/lib64/libbench.so")
