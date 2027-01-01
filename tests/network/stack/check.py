"""Exercise the complete driver path with independent host TCP and UDP peers."""
from pathlib import Path
import os
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from echo import start

root = Path(__file__).resolve().parents[3]
fixture = Path(__file__).resolve().parent
out = Path(sys.argv[1])
stage = root / 'build/network'
port = start()
modules = stage / 'ns.modules'
modules.write_text((fixture / 'modules.list').read_text().replace('PORT',str(port)))
subprocess.run(['make','-C',out,'E=ns3','elfimage',f'MODULES_LIST={modules}',
                f'MODULE_SEARCH_PATH={fixture}:{sys.argv[2]}:{out}/bin/amd64_gen/l4f'],check=True)
accel = os.getenv('L4RE_ACCEL','kvm')
cmd = ['qemu-system-x86_64','-kernel',out / 'images/l4re_ns3.elf','-machine','q35',
       '-accel',accel,'-cpu','host' if accel=='kvm' else 'max','-smp','2','-m','768',
       '-display','none','-serial','stdio','-monitor','none','-no-reboot',
       '-netdev','user,id=lan','-device','virtio-net-pci,netdev=lan,disable-legacy=on']
with (stage / 'netstack.log').open('wb') as log:
    with subprocess.Popen(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT) as vm:
        try:
            for line in vm.stdout:
                log.write(line)
                if b'netstack|' in line:
                    print(line.decode(errors='replace').strip(),flush=True)
                if b'netstack3: passed' in line:
                    break
                if b'FATAL:' in line:
                    raise RuntimeError('guest failure')
            else:
                raise RuntimeError('QEMU exited before completion')
        finally:
            vm.terminate()
