"""QMP commands for the benchmark's private Unix sockets."""

import json
import socket


def request(path, command):
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(1)
        s.connect(path)
        with s.makefile("rwb") as f:
            if "QMP" not in json.loads(f.readline()):
                raise ValueError("No greeting")
            for method in ("qmp_capabilities", command):
                f.write(json.dumps({"execute": method}).encode() + b"\n")
                f.flush()
                while line := f.readline():
                    obj = json.loads(line)
                    if "error" in obj:
                        raise ValueError(obj["error"])
                    if "return" in obj:
                        result = obj["return"]
                        break
                else:
                    raise EOFError
            return result


if __name__ == "__main__":
    request("home.sock", "quit")
