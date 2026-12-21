"""Linux root integration test with three isolated network namespaces."""
from pathlib import Path
import os
import secrets
import subprocess
import tempfile
import time

BIN = Path(__file__).resolve().parents[1] / "bin/xtun"


def run(*args):
    subprocess.run(args, check=True, timeout=5, stdout=subprocess.DEVNULL)


def main(root):
    names = [f"xtun-{os.getpid()}-{i}" for i in range(3)]
    created, processes = [], []
    key = secrets.token_hex(32)

    def ns(i, *args):
        return ["ip", "netns", "exec", names[i], *args]

    def start(i, addr):
        folder = root / str(len(processes))
        folder.mkdir()
        mode = "client" if i else "server"
        conf = f"psk={key}\naddress=10.77.0.{addr}\n"
        if i:
            conf += f"endpoint=192.0.{i}.1\npeer_address=10.77.0.1\narq={i%2}\n"
        else:
            conf += "peer_address=10.77.0.2, 10.77.0.3\n"
        (folder / (mode + ".cfg")).write_text(conf)
        log = folder / "output"
        with log.open("w") as out:
            proc = subprocess.Popen(ns(i, str(BIN), mode, *([] if i else ["--foreground"])),
                                    cwd=folder, stdout=out, stderr=subprocess.STDOUT)
        processes.append(proc)
        return proc, log

    def wait(pair, marker):
        proc, log = pair
        deadline = time.monotonic() + 5
        while marker not in log.read_text():
            if proc.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError(log.read_text())
            time.sleep(.03)

    def ping(i, addr):
        run(*ns(i, "ping", "-c", "3", "-i", "0.1", "-W", "1", f"10.77.0.{addr}"))

    try:
        for name in names:
            run("ip", "netns", "add", name)
            created.append(name)
        for i in (1, 2):
            run(*ns(0, "ip", "link", "add", f"s{i}", "type", "veth", "peer", "name", "wan", "netns", names[i]))
            for j, dev, host in [(0, f"s{i}", 1), (i, "wan", 2)]:
                run(*ns(j, "ip", "addr", "add", f"192.0.{i}.{host}/30", "dev", dev))
                run(*ns(j, "ip", "link", "set", dev, "up"))
        server = start(0, 1)
        wait(server, "LISTEN ")
        first = start(1, 2)
        wait(first, "READY ")
        duplicate = start(2, 2)
        wait(server, "peer tunnel parameters mismatch")
        assert "READY " not in duplicate[1].read_text()
        duplicate[0].terminate()
        duplicate[0].wait(timeout=3)
        second = start(2, 3)
        wait(second, "READY ")
        for i in (1, 2):
            ping(i, 1)
            ping(0, i + 1)
        first[0].terminate()
        first[0].wait(timeout=3)
        ping(2, 1)
        wait(start(1, 2), "READY ")
        ping(0, 2)
        ping(0, 3)
        print("multi-client TUN, duplicate rejection, disconnect and reconnect passed")
    except Exception:
        for log in root.glob("*/output"):
            print(log, log.read_text()[:1200])
        raise
    finally:
        for proc in processes:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
        for name in reversed(created):
            run("ip", "netns", "del", name)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder))
