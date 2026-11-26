#!/usr/bin/env python3
"""Exercise the installed binary on a disposable X11 display and session bus."""
import configparser
import gzip
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time
import zipfile

BIN = Path(sys.argv[1]).resolve()
PROCESSES = []
ROOT = Path(__file__).resolve().parents[1]


def start(*args, **kwargs):
    process = sp.Popen(args, **kwargs)
    PROCESSES.append(process)
    return process


def run(*args, **kwargs):
    return sp.check_output(args, timeout=10, **kwargs)


def wait_for(probe, description, timeout=10):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        try:
            result = probe()
            if result:
                return result
        except sp.CalledProcessError:
            pass
        time.sleep(0.06)
    raise AssertionError(description)


def ctl(*args):
    return run(BIN, "ctl", *args, stderr=sp.DEVNULL).decode().strip()


def status():
    return json.loads(ctl("status"))


def window(name):
    return wait_for(lambda: run("xdotool", "search", "--onlyvisible", "--name", f"^{name}$").splitlines()[-1].decode(),
                    f"Window never appeared: {name}")


def key(win, *keys):
    run("xdotool", "windowfocus", "--sync", win, "key", "--clearmodifiers", *keys)


def typing(win, value):
    run("xdotool", "windowfocus", "--sync", win, "type", "--clearmodifiers", "--", value)


def click(win, x, y, button=1):
    run("xdotool", "mousemove", "--window", win, str(x), str(y), "click", str(button))


def drag(win, source, destination):
    run("xdotool", "mousemove", "--window", win, *map(str, source), "mousedown", "1")
    time.sleep(0.1)
    run("xdotool", "mousemove", "--window", win, *map(str, destination))
    time.sleep(0.1)
    run("xdotool", "mouseup", "1")


def rows():
    return json.loads(ctl("list"))


def wait_file(path):
    wait_for(path.exists, f"Missing {path}")


def test_explorer(home):
    for name in ("Camera", "Handoff", "Project"):
        (home / name).mkdir()
    (home / "archive.zip").touch()
    (home / "one.txt").write_text("one")
    (home / "two.txt").write_text("22")
    (home / ".hidden").touch()
    app = start(BIN, home)
    win = window("Dirlane")
    wait_for(lambda: status()["visible"] == 6, "Initial directory")
    assert status()["location"] == str(home)
    drag(win, (489, 70), (550, 70))
    state_path = Path(os.environ["XDG_STATE_HOME"]) / "dirlane" / "state.ini"
    wait_file(state_path)
    saved = configparser.ConfigParser()
    saved.read(state_path)
    assert saved.getint("widths", "name") == 326, state_path.read_text()
    drag(win, (274, 103), (100, 107))
    wait_for(lambda: any(p["name"] == "Camera" for p in json.loads(ctl("favorites"))), "Drag to favorites")
    click(win, 274, 103)
    wait_for(lambda: status()["selected"] == [str(home / "Camera")], "Click did not select the first row")
    key(win, "shift+Down")
    assert status()["selected"] == [str(home / "Camera"), str(home / "Handoff")]
    key(win, "ctrl+l")
    typing(win, str(home / "Project"))
    key(win, "Return")
    wait_for(lambda: status()["location"] == str(home / "Project"), "Ctrl+L navigation")
    key(win, "alt+Left")
    wait_for(lambda: status()["location"] == str(home), "Back navigation")
    key(win, "alt+Right")
    wait_for(lambda: status()["location"] == str(home / "Project"), "Forward navigation")
    key(win, "alt+Up")
    wait_for(lambda: status()["location"] == str(home), "Parent navigation")
    key(win, "slash")
    typing(win, "onx")
    wait_for(lambda: status()["query"] == "onx", "Live search")
    assert [r["name"] for r in rows()] == ["one.txt"]
    key(win, "Escape")
    wait_for(lambda: status()["query"] is None, "Search did not clear")
    key(win, "ctrl+h")
    wait_for(lambda: status()["hidden"] and status()["visible"] == 7, "Hidden toggle")
    key(win, "ctrl+2", "F4", "ctrl+plus")
    wait_for(lambda: status()["view"] == "icons" and status()["inspector"] and status()["zoom"] == 110, "View shortcuts")
    key(win, "ctrl+3", "ctrl+0", "F4", "ctrl+1")
    ctl("select", "one.txt")
    key(win, "shift+Return")
    typing(win, "report")
    key(win, "Return")
    wait_file(home / "report.txt")
    ctl("select", "report.txt", "two.txt")
    key(win, "shift+Return")
    wait_for(lambda: len(json.loads(ctl("bulk", "plan"))) == 2, "Bulk rename did not open")
    ctl("bulk", "configure", "draft-", "", "7", "2", "0", "before")
    ctl("bulk", "edit", "1", "archive.zip")
    assert json.loads(ctl("bulk", "plan"))[0]["problem"] == "Already exists"
    ctl("bulk", "edit", "1", "draft-07-report.txt")
    ctl("bulk", "apply")
    wait_file(home / "draft-07-report.txt")
    wait_file(home / "draft-08-two.txt")
    wait_for(lambda: not status()["busy"], "Bulk rename did not complete")
    ctl("action", "undo")
    wait_file(home / "report.txt")
    wait_file(home / "two.txt")
    key(win, "ctrl+shift+n")
    typing(win, "Client Notes")
    key(win, "Return")
    wait_file(home / "Client Notes")
    key(win, "ctrl+shift+n", "Escape")
    assert not (home / "New Folder").exists()
    (home / "watched.txt").touch()
    wait_for(lambda: any(r["name"] == "watched.txt" for r in rows()), "External update was not detected")
    ctl("select", "report.txt")
    key(win, "ctrl+c")
    assert b"file:" in run("xclip", "-selection", "clipboard", "-target", "text/uri-list", "-o")
    ctl("go", str(home / "Handoff"))
    wait_for(lambda: status()["location"] == str(home / "Handoff"), "Open copy destination")
    key(win, "ctrl+v")
    wait_file(home / "Handoff" / "report.txt")
    ctl("go", str(home))
    wait_for(lambda: status()["location"] == str(home), "Open source again")
    ctl("select", "two.txt")
    key(win, "ctrl+x")
    assert run("xclip", "-selection", "clipboard", "-target", "x-special/gnome-copied-files", "-o").startswith(b"cut\n")
    ctl("go", str(home / "Handoff"))
    wait_for(lambda: status()["location"] == str(home / "Handoff"), "Open cut destination")
    key(win, "ctrl+v")
    wait_file(home / "Handoff" / "two.txt")
    assert not (home / "two.txt").exists()
    ctl("select", "two.txt")
    key(win, "Delete")
    wait_for(lambda: not (home / "Handoff" / "two.txt").exists(), "File was not trashed")
    wait_for(lambda: not status()["busy"], "Trash move did not complete")
    key(win, "ctrl+z")
    wait_file(home / "Handoff" / "two.txt")
    wait_for(lambda: not status()["busy"], "Undo did not complete")
    wait_for(lambda: any(r["name"] == "two.txt" for r in rows()), "Restored file not listed")
    ctl("select", "two.txt")
    key(win, "Delete")
    wait_for(lambda: not (home / "Handoff" / "two.txt").exists(), "File was not trashed again")
    ctl("go", "trash:///")
    wait_for(lambda: status()["location"] == "trash:///" and rows(), "Trash contents")
    item = next(r for r in rows() if r["name"] == "two.txt")
    ctl("select", item["uri"])
    ctl("restore")
    wait_file(home / "Handoff" / "two.txt")
    ctl("go", str(home))
    wait_for(lambda: status()["location"] == str(home), "Back at test folder")
    with zipfile.ZipFile(home / "good.zip", "w") as zf:
        zf.writestr("assembly/hello.txt", b"zip test")
    (home / "plain.gz").write_bytes(gzip.compress(b"raw gzip"))
    with zipfile.ZipFile(home / "bad.zip", "w") as zf:
        zf.writestr("../bad-escape.txt", b"escape")
    wait_for(lambda: any(r["name"] == "bad.zip" for r in rows()), "New archives")
    ctl("select", "good.zip", "plain.gz")
    ctl("extract-to", str(home / "Handoff"))
    wait_file(home / "Handoff" / "assembly" / "hello.txt")
    wait_file(home / "Handoff" / "plain")
    assert (home / "Handoff" / "plain").read_bytes() == b"raw gzip"
    wait_for(lambda: not status()["busy"], "Extract did not finish")
    ctl("select", "bad.zip")
    ctl("extract-to", str(home / "Handoff"))
    wait_for(lambda: "unsafe path" in (status()["notice"] or ""), "Unsafe archive was not rejected")
    assert not (home / "bad-escape.txt").exists()
    ctl("favorite", str(home / "Handoff"), "Staging")
    assert any(p["name"] == "Staging" for p in json.loads(ctl("favorites")))
    ctl("quit")
    assert app.wait(timeout=5) == 0


def picked(win, filename):
    key(win, "slash")
    typing(win, filename)
    key(win, "Return", "Return")


def test_picker(home):
    proc = start(BIN, "pick", "--title", "Approval upload", "--from", home, "--glob", "*.txt", stdout=sp.PIPE)
    win = window("Approval upload")
    time.sleep(0.3)
    picked(win, "report")
    assert proc.communicate(timeout=5)[0] == os.fsencode(home / "report.txt") + b"\0"
    assert proc.returncode == 0
    proc = start(BIN, "pick", "--title", "Approval folder", "--folder", "--from", home, stdout=sp.PIPE)
    win = window("Approval folder")
    key(win, "Escape")
    assert proc.communicate(timeout=5)[0] == b"" and proc.returncode == 1


def test_portal(home):
    service = start(BIN, "--portal-service")
    bus = "org.freedesktop.impl.portal.desktop.dirlane"
    iface = "org.freedesktop.impl.portal.FileChooser"
    path = "/org/freedesktop/portal/desktop"

    def portal(method, title, options, token):
        return start("gdbus", "call", "--session", "--timeout", "15", "--dest", bus, "--object-path", path,
                     "--method", f"{iface}.{method}",
                     f"/org/freedesktop/portal/desktop/request/dirlane/{token}",
                     "org.example.DirlaneTest", "", title, options, stdout=sp.PIPE, stderr=sp.PIPE, text=True)

    run("gdbus", "wait", "--session", "--timeout", "5", bus)
    options = "{'current_folder': <b'" + str(home) + "'>, 'filters': <[('Text', [(uint32 0, '*.[tT][xX][tT]')])]>}"
    call = portal("OpenFile", "Portal upload", options, "open")
    win = window("Portal upload")
    time.sleep(0.3)
    picked(win, "report")
    output, errors = call.communicate(timeout=5)
    assert call.returncode == 0 and "uint32 0" in output and (home / "report.txt").as_uri() in output, (output, errors)
    options = "{'current_folder': <b'" + str(home) + "'>, 'current_name': <'export.txt'>}"
    call = portal("SaveFile", "Portal save", options, "save")
    win = window("Portal save")
    time.sleep(0.3)
    key(win, "Return")
    output, errors = call.communicate(timeout=5)
    assert call.returncode == 0 and "uint32 0" in output and (home / "export.txt").as_uri() in output, (output, errors)
    call = portal("OpenFile", "Portal cancel", "{}", "cancel")
    win = window("Portal cancel")
    key(win, "Escape")
    output, errors = call.communicate(timeout=5)
    assert call.returncode == 0 and "uint32 1" in output, (output, errors)
    service.terminate()
    service.wait(timeout=5)


def main():
    with tempfile.TemporaryDirectory(prefix="dirlane-tests-") as tmp:
        fixture = Path(tmp)
        home = fixture / "home"
        home.mkdir()
        os.environ["HOME"] = str(home)
        for name in ("CONFIG", "STATE", "DATA", "CACHE"):
            directory = fixture / name.lower()
            directory.mkdir()
            os.environ["XDG_" + name + "_HOME"] = str(directory)
        runtime = fixture / "runtime"
        runtime.mkdir(mode=0o700)
        os.environ["XDG_RUNTIME_DIR"] = str(runtime)
        os.environ["G_DEBUG"] = "fatal-criticals"
        try:
            test_explorer(home)
            test_picker(home)
            test_portal(home)
        finally:
            for process in reversed(PROCESSES):
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=2)
                    except sp.TimeoutExpired:
                        process.kill()
                        process.wait()
    print("Dirlane X11, file operations, CLI picker, and portal checks passed.")


if __name__ == "__main__":
    main()
