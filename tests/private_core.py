import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def main():
    daemon, config_dir, module_dir, spa_dir, test, cti = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="pipewire-gentl-", dir=".") as directory:
        root = Path(directory).resolve()
        devices = root / "devices.conf"
        devices.write_text(
            "camera-a test-source-a output_1 8 4 100000 10\n"
            "camera-b test-source-b output_1 5 3\n",
            encoding="utf-8",
        )
        env = {
            **os.environ,
            "PIPEWIREAO_CONFIG_DIR": config_dir,
            "PIPEWIREAO_MODULE_DIR": module_dir,
            "PIPEWIREAO_SPA_PLUGIN_DIR": spa_dir,
            "PIPEWIREAO_RUNTIME_DIR": str(root),
            "PIPEWIREAO_REMOTE": "gentl-test",
            "PIPEWIREAO_LOG_SYSTEMD": "false",
            "PIPEWIRE_GENTL_CONFIG": str(devices),
            "XDG_CONFIG_HOME": str(root / "config"),
        }
        env.pop("PIPEWIREAO_CONFIG_NAME", None)
        config = root / "daemon.conf"
        config.write_text("""
context.properties = {
    core.daemon = true
    core.name = gentl-test
    support.dbus = false
}
context.spa-libs = { support.* = support/libspa-support }
context.modules = [
    { name = libpipewire-module-scheduler-v1 }
    { name = libpipewire-module-protocol-native }
    { name = libpipewire-module-access args = { access.socket = { gentl-test = "unrestricted" } } }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-link-factory }
]
""", encoding="utf-8")
        log = root / "daemon.log"
        with log.open("w") as output, subprocess.Popen(
                [daemon, "-c", str(config)], env=env,
                stdout=output, stderr=subprocess.STDOUT) as server:
            try:
                deadline = time.monotonic() + 5
                while not (root / "gentl-test").is_socket():
                    if server.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError("private PipeWireAO core did not start")
                    time.sleep(0.01)
                subprocess.run([test, cti], env=env, check=True, timeout=16)
            except (RuntimeError, subprocess.SubprocessError):
                print(log.read_text(encoding="utf-8"), file=sys.stderr)
                raise
            finally:
                if server.poll() is None:
                    server.terminate()
                    try:
                        server.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        server.kill()


if __name__ == "__main__":
    main()
