# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run with python3 dconfig_private_bus.py /path/to/dde-dconfig-daemon."""

import argparse
import contextlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


SERVICE = "org.desktopspec.ConfigManager"


@contextlib.contextmanager
def process(command, env, **kwargs):
    child = subprocess.Popen(command, env=env, **kwargs)
    try:
        yield child
    finally:
        child.terminate()
        try:
            child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()
            raise


def verify(daemon, root):
    state = root / "state"
    state.mkdir()
    data = root / "dsg"
    meta = data / "configs/demo/prefs.json"
    meta.parent.mkdir(parents=True)
    item = dict(value="A", serial=0, permissions="readwrite")
    meta.write_text(json.dumps(dict(magic="dsg.config.meta", version="1.0", contents={
        "user": item, "shared": dict(item, flags=["global"]),
        "locked": dict(item, permissions="readonly"),
    })))
    env = dict(os.environ, HOME=str(root), STATE_DIRECTORY=str(state),
               DSG_DATA_DIRS=str(data), LOGS_DIRECTORY=str(root / "logs"),
               XDG_CONFIG_HOME=str(root / "config"), XDG_CACHE_HOME=str(root / "cache"))
    env.pop("DSG_CONFIG_CONNECTION_DISABLE_DBUS", None)
    with process(["dbus-daemon", "--session", "--nofork", "--print-address=1"],
                 env, stdout=subprocess.PIPE, text=True) as bus:
        address = bus.stdout.readline().strip()
        if not address:
            raise RuntimeError("Private bus did not start")
        env.update(DBUS_SYSTEM_BUS_ADDRESS=address, DBUS_SESSION_BUS_ADDRESS=address)
        exercise(daemon, env, meta, state)


def exercise(daemon, env, meta, state):
    manager = f"/demo/prefs/{os.getuid()}"

    def call(method, *args, path="/", error=None):
        result = subprocess.run(["gdbus", "call", "--address", env["DBUS_SYSTEM_BUS_ADDRESS"],
                                 "--dest", SERVICE, "--object-path", path,
                                 "--method", SERVICE + "." + method, *args],
                                env=env, capture_output=True, timeout=5, text=True)
        if error:
            if not result.returncode or error not in result.stderr:
                raise RuntimeError((method, result.stdout, result.stderr))
        elif result.returncode:
            raise RuntimeError((method, result.stderr))
        return result.stdout

    def acquire():
        if manager not in call("acquireManager", "demo", "prefs", ""):
            raise RuntimeError("Unexpected Manager path")

    def check(user, shared):
        for key, expected in (("user", user), ("shared", shared)):
            value = call("Manager.value", key, path=manager)
            if f"'{expected}'" not in value:
                raise RuntimeError((key, expected, value))

    @contextlib.contextmanager
    def running():
        # Keep Managers alive across the short-lived gdbus processes.
        with process([daemon, "-t", "30000"], env) as server:
            for _ in range(100):
                if server.poll() is not None:
                    raise RuntimeError("Daemon exited at startup")
                try:
                    call("delayReleaseTime")
                    break
                except RuntimeError:
                    time.sleep(0.05)
            else:
                raise RuntimeError("Daemon did not acquire its bus name")
            acquire()
            yield
        if server.returncode:
            raise RuntimeError(("Shutdown failed", server.returncode))

    with running():
        check("A", "A")
        call("Manager.setValue", "locked", "<'B'>", path=manager, error="AccessDenied")
        for key in ("user", "shared"):
            call("Manager.setValue", key, "<'B'>", path=manager)
        meta.write_text(meta.read_text() + "\n")
        call("reload")
        blocker = state / ".config"
        blocker.touch()
        call("sync", str(meta), error="org.freedesktop.DBus.Error.Failed")
        blocker.unlink()
        call("sync", str(meta))
        check("B", "B")

    with running():
        check("B", "B")
        call("Manager.setValue", "user", "<'pending'>", path=manager)
        call("removeUserData", str(os.getuid()))
        acquire()
        check("A", "B")
        call("Manager.setValue", "shared", "<'shutdown'>", path=manager)

    with running():
        check("A", "shutdown")
    print("PASS: sync failure, retry, reload, deletion and SIGTERM recovery")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon", type=Path)
    args = parser.parse_args()
    if os.getuid() == 0:
        parser.error("Run as a non-root test user")
    with tempfile.TemporaryDirectory() as folder:
        verify(str(args.daemon.resolve(strict=True)), Path(folder))
