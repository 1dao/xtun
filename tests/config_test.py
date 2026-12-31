"""CLI validation, no sockets/adapters/routes. Works on Windows and Linux."""
import os
import sys
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(os.environ.get("XTUN_BIN", str(ROOT/"bin"/("xtun.exe" if os.name=="nt" else "xtun")))).resolve()
COMMAND = [str(BIN)] + (["--tunnel-worker"] if BIN.name.lower() == "xtun_xui.exe" else [])

def main():
    with tempfile.TemporaryDirectory(dir=ROOT/"build",prefix="config-") as folder:
        folder=Path(folder)
        key=folder/"peer.key"
        def call(*args):return subprocess.run([*COMMAND,*map(str,args)],cwd=folder,text=True,capture_output=True,timeout=10)
        assert call("keygen",key).returncode==0
        original=key.read_bytes()
        assert len(original)==64
        assert call("keygen",key).returncode!=0 and key.read_bytes()==original
        base=dict(endpoint="192.0.2.2",identity="test-peer",psk=original.decode(),address="10.77.0.2",peer_address="10.77.0.1")
        def check(changes,expected,mode="client"):
            config={k:v for k,v in (base|changes).items() if v is not None}
            def encode(value):
                if isinstance(value,list): return ", ".join(value)
                if isinstance(value,bool): return str(value).lower()
                return str(value)
            path=folder/f"{mode}.cfg"
            path.write_text("".join(f"{k}={encode(v)}\n" for k,v in config.items()))
            result=call(mode,"--check")
            assert (result.returncode==0)==expected,(changes,result.stdout,result.stderr)
            assert original.decode() not in result.stdout+result.stderr
        check({},True)
        peers = {"peer_address": "10.77.0.1, 10.77.0.3"}
        check(peers, True, "server")
        check(peers, False)
        check(peers | {"routes":"192.168.0.0/24"}, False, "server")
        for invalid in ("10.77.0.1,", "10.77.0.1,10.77.0.1", "10.77.0.1,10.77.0.2"):
            check({"peer_address":invalid}, False, "server")
        for count in (16, 17):
            check({"peer_address":[f"10.77.1.{i+1}" for i in range(count)]}, count == 16, "server")
        check({"identity":None},True)
        check({"identity":None},True,"server")
        for mtu in (0, 1280, 1300, 1400): check({"mtu":mtu},True)
        for mtu in (-1, 1, 1279, 1401, "auto", "1300x"): check({"mtu":mtu},False)
        for arq in (0, 1): check({"arq":arq},True)
        for arq in (-1, 2, "true", "1x"): check({"arq":arq},False)
        for arq_log in (0, 1): check({"arq_log":arq_log},True)
        for arq_log in (-1, 2, "true", "1x"): check({"arq_log":arq_log},False)
        check({"full_tunnel":False,"routes":["198.19.0.0/24", "203.0.113.0/24"]},True)
        check({"full_tunnel":False,"routes":"198.19.0.0/24,"},False)
        check({"full_tunnel":False,"routes":["0.0.0.0/0"]},False)
        check({"full_tunnel":False,"routes":["192.0.2.0/24"]},False)
        check({"full_tunnel":False,"routes":["10.77.0.0/24"]},False)
        check({"full_tunnel":False,"routes":["198.19.0.1/24"]},False)
        check({"address":"10.77.0.1"},False)
        check({"port":65536},False)
        check({"name":"bad;name"},False)
        check({"identity":""},False)
        check({"local_networks":["198.19.0.0/24"]},True)
        check({"full_tunnel":False,"local_networks":["192.168.1.0/24"],"routes":["10.10.0.0/16"]},True)
        check({"full_tunnel":False,"local_networks":["192.168.1.1/24"]},False)
        check({"full_tunnel":False,"local_networks":"192.168.1.0/24,"},False)
        check({"local_networks":["198.19.0.0/24"]},True,"server")
        check({"local_networks":["0.0.0.0/0"]},True,"server")
        windows = os.name == "nt"
        check({"PostUp":"touch hook-ran; false","PostDown":"touch hook-ran"},not windows,"server")
        check({"PostUp":"touch hook-ran"},False)
        assert not (folder/"hook-ran").exists()
        full_supported = windows or sys.platform == "darwin"
        check({"full_tunnel":True},full_supported)
        check({"full_tunnel":True,"dns":"1.1.1.1"},full_supported)
        check({"full_tunnel":True,"dns":"192.0.2.2"},False)
        check({"full_tunnel":True,"peer_address":"192.0.2.2"},False)
        check({"full_tunnel":True,"routes":["198.19.0.0/24"]},False)
        check({"full_tunnel":True,"bind":"192.0.2.3"},False)
        check({"full_tunnel":True},False,"server")
        check({"full_tunnel":"sometimes"},False)
        check({"full_tunnel":False,"dns":"1.1.1.1"},False)
        check({"dns":"1.1.1.1"},windows)
        check({"routes":["198.19.0.0/24"]},not windows)
        check({"full_tunnel":False},True)
        path = folder / "client.cfg"
        work = "".join(f"work.{k}={v}\n" for k, v in base.items())
        personal = "".join(f"personal.{k}={v}\n" for k, v in
                           (base | {"endpoint":"203.0.113.1", "psk":"invalid"}).items())
        # Infer groups from keys, never from comments or dotted IPv4 values.
        path.write_text("# ignored.endpoint=192.0.2.3\n" + work)
        assert call("client", "--check").returncode == 0
        assert call("client", "--tag", "work", "--check").returncode == 0
        path.write_text(work + personal)
        assert call("client", "--check").returncode != 0
        assert call("client", "--tag", "work", "--check").returncode == 0
        assert call("client", "--tag", "personal", "--check").returncode != 0
        assert call("client", "--tag", "unknown", "--check").returncode != 0
        path.write_text("tags=work\n" + work + personal)
        assert call("client", "--check").returncode == 0
        assert call("client", "--tag", "personal", "--check").returncode != 0
        for key in ("bad!.endpoint", ".endpoint", "work.", "work.extra.endpoint"):
            path.write_text(work + key + "=192.0.2.3\n")
            assert call("client", "--check").returncode != 0
        path.write_text(work + "".join(f"tag{i}.endpoint=192.0.2.3\n" for i in range(64)))
        assert call("client", "--tag", "work", "--check").returncode != 0
        path.write_text("tags=work, personal\n" + work + personal)
        assert call("client", "--tag", "work", "--check").returncode == 0
        assert call("client", "--tag", "personal", "--check").returncode != 0
        assert call("client", "--tag", "unknown", "--check").returncode != 0
        assert call("client", "--check").returncode != 0
        assert call("client", path, "--tag", "work", "--check").returncode != 0
        (folder / "server.cfg").write_bytes(path.read_bytes())
        assert call("server", "--check").returncode != 0
        path.write_text("tags=work\n" + work)
        assert call("client", "--check").returncode == 0
        path.write_text("tags=work,work\n" + work)
        assert call("client", "--tag", "work", "--check").returncode != 0
        # Untagged fields must never fill missing fields in the selected block.
        path.write_text("tags=work\nendpoint=192.0.2.2\n" + work.replace("work.endpoint=192.0.2.2\n", ""))
        assert call("client", "--tag", "work", "--check").returncode != 0
        path.write_text("tags=work\npsk=" + original.decode() + "\n" +
                        work.replace("work.psk=" + original.decode() + "\n", ""))
        assert call("client", "--tag", "work", "--check").returncode == 0
        path.write_text(path.read_text() + "work.psk=invalid\n")
        assert call("client", "--tag", "work", "--check").returncode != 0
        check({"psk":"not-a-secret-key"},False)
        print("PASS CLI/configuration validation, tag isolation, split-route guards, and key handling")

if __name__=="__main__":main()
