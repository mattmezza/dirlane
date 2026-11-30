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


def windows():
    return set(run("xdotool", "search", "--onlyvisible", "--name", "^Dirlane$").decode().splitlines())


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


def planned_names():
    return [row["name"] for row in json.loads(ctl("bulk", "plan"))]


def wait_file(path):
    wait_for(path.exists, f"Missing {path}")


def saved_state():
    saved = configparser.ConfigParser(interpolation=None)
    saved.read(Path(os.environ["XDG_STATE_HOME"]) / "dirlane" / "state.ini")
    return saved


def test_explorer(home):
    for name in ("Camera", "Handoff", "Project"):
        (home / name).mkdir()
    (home / "archive.zip").touch()
    (home / "one.txt").write_text("one")
    (home / "two.txt").write_text("22")
    (home / ".hidden").touch()
    state = Path(os.environ["XDG_STATE_HOME"]) / "dirlane" / "state.ini"
    state.parent.mkdir()
    state.write_text(f"[favorites]\npaths={home.as_uri()};\nlabels=Home;\n")
    app = start(BIN, home)
    win = window("Dirlane")
    wait_for(lambda: status()["visible"] == 6, "Initial directory")
    assert status()["location"] == str(home)
    assert status()["visibleBytes"] == 5 and status()["freeBytes"] > 0
    assert status()["autoInspector"] and not status()["inspector"]
    assert [p["name"] for p in json.loads(ctl("favorites"))] == ["Home", "Trash"], "Recover pinned Trash from legacy state"
    click(win, 1086, 26, 3)
    wait_for(lambda: not status()["autoInspector"], "Disable automatic inspector from toolbar")
    assert not saved_state().getboolean("layout", "auto-inspector")
    drag(win, (489, 70), (550, 70))
    group = "folder " + home.as_uri()
    wait_for(lambda: saved_state().getint(group, "name", fallback=0) == 326, "Persist resized Name column")
    drag(win, (274, 103), (100, 107))
    wait_for(lambda: any(p["name"] == "Camera" for p in json.loads(ctl("favorites"))), "Drag to favorites")
    drag(win, (100, 162), (80, 98))
    wait_for(lambda: [p["name"] for p in json.loads(ctl("favorites"))] == ["Camera", "Home", "Trash"],
             "Reorder favorites")
    click(win, 100, 162, 3)
    key(win, "Down", "Down", "Return")
    typing(win, "Wastebasket")
    key(win, "Return")
    assert [p["name"] for p in json.loads(ctl("favorites"))] == ["Camera", "Home", "Wastebasket"]
    removed = sp.run([BIN, "ctl", "unfavorite", "trash:"], capture_output=True, timeout=10)
    assert removed.returncode != 0 and b"Trash stays in Favorites" in removed.stderr
    ctl("favorite", "trash:///", "Trash")
    click(win, 300, 500, 3)
    key(win, *["Down"] * 5, "Return", "Down", "Down", "Return")
    assert status()["sort"] == "size", "Sort from empty-space context menu"
    ctl("sort", "name", "asc")
    click(win, 274, 103)
    wait_for(lambda: status()["selected"] == [str(home / "Camera")], "Click did not select the first row")
    assert not status()["inspector"]
    click(win, 1086, 26, 3)
    wait_for(lambda: status()["autoInspector"], "Enable automatic inspector from toolbar")
    assert status()["inspector"]
    key(win, "shift+Down")
    assert status()["selected"] == [str(home / "Camera"), str(home / "Handoff")]
    assert not status()["inspector"]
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
    key(win, "ctrl+a")
    typing(win, "alpha beta gamma")
    key(win, "ctrl+Left", "ctrl+Left", "ctrl+Delete")
    wait_for(lambda: status()["query"] == "alpha  gamma", "Word navigation and deletion")
    key(win, "Home", "ctrl+shift+Right")
    typing(win, "delta")
    wait_for(lambda: status()["query"] == "delta  gamma", "Word range selection")
    key(win, "End", "ctrl+BackSpace")
    wait_for(lambda: status()["query"] == "delta  ", "Backspace by word")
    key(win, "Escape")
    wait_for(lambda: status()["query"] is None, "Search did not clear")
    key(win, "ctrl+h")
    wait_for(lambda: status()["hidden"] and status()["visible"] == 7, "Hidden toggle")
    key(win, "ctrl+2", "F4", "ctrl+plus")
    wait_for(lambda: status()["view"] == "icons" and status()["inspector"] and status()["zoom"] == 110, "View shortcuts")
    key(win, "ctrl+3", "ctrl+0", "F4", "ctrl+1")
    drag(win, (973, 704), (1048, 704))
    wait_for(lambda: status()["zoom"] == 200, "Zoom slider")
    click(win, 1085, 704)
    wait_for(lambda: status()["zoom"] == 100, "Zoom reset")
    ctl("select", "one.txt")
    key(win, "shift+Return")
    typing(win, "report")
    key(win, "Return")
    wait_file(home / "report.txt")
    report_y = 103 + 30 * next(i for i, row in enumerate(rows()) if row["name"] == "report.txt")
    click(win, 300, report_y, 3)
    key(win, *["Down"] * 7, "Return")
    assert run("xclip", "-selection", "clipboard", "-o").decode().strip() == str(home / "report.txt")
    ctl("select", "report.txt", "two.txt")
    assert status()["selectedBytes"] == 5 and not status()["inspector"]
    click(win, 300, report_y, 3)
    key(win, *["Down"] * 5, "Return")  # Wraps to Bulk rename when Copy path is absent.
    click(win, 120, 247)
    typing(win, "draft-")
    wait_for(lambda: planned_names() == ["draft-01-report.txt", "draft-02-two.txt"], "Live prefix preview")
    click(win, 720, 247)
    typing(win, "3")
    assert planned_names() == ["draft-001-report.txt", "draft-002-two.txt"], "Live digits preview"
    key(win, "Escape")
    assert planned_names() == ["draft-01-report.txt", "draft-02-two.txt"], "Escape restores the prior rule"
    click(win, 320, 288)
    assert planned_names() == ["draft-01.txt", "draft-02.txt"], "Replace the original names"
    click(win, 520, 247)
    typing(win, "7")
    assert planned_names() == ["draft-07.txt", "draft-08.txt"], "Live start preview"
    ctl("bulk", "configure", "draft-", "", "7", "2", "0", "before", "replace-name")
    assert planned_names() == ["draft-07.txt", "draft-08.txt"]
    click(win, 650, 359)
    key(win, "ctrl+a")
    typing(win, "archive.zip")
    assert json.loads(ctl("bulk", "plan"))[0]["problem"] == "Already exists", "Live collision check"
    key(win, "Escape")
    assert planned_names() == ["draft-07.txt", "draft-08.txt"], "Escape restores the prior row"
    ctl("bulk", "edit", "1", "draft-07-report.txt")
    click(win, 330, 247)
    typing(win, "-v2")
    assert planned_names() == ["draft-07-report.txt", "draft-08-v2.txt"], "Individual edit survives a rule change"
    click(win, 990, 525)
    wait_file(home / "draft-07-report.txt")
    wait_file(home / "draft-08-v2.txt")
    wait_for(lambda: not status()["busy"], "Bulk rename did not complete")
    ctl("action", "undo")
    wait_file(home / "report.txt")
    wait_file(home / "two.txt")
    key(win, "ctrl+shift+n")
    typing(win, "Client Notes")
    key(win, "Return")
    wait_file(home / "Client Notes")
    key(win, "ctrl+shift+n")
    wait_file(home / "New Folder")
    key(win, "Escape")
    wait_for(lambda: not (home / "New Folder").exists(), "Cancel inline folder creation")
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
    item_y = 103 + 30 * next(i for i, row in enumerate(rows()) if row["name"] == "two.txt")
    click(win, 300, item_y, 3)
    key(win, "Up", "Return")
    wait_for(lambda: not (home / "Handoff" / "two.txt").exists(), "Trash must be the last file menu action")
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


def test_windows_and_trash(home):
    source = home / "Project"
    sibling = home / "Camera"
    data = Path(os.environ["XDG_DATA_HOME"])
    applications = data / "applications"
    applications.mkdir()
    opened = data / "opened-from-inspector"
    opener = data / "open-test-file"
    opener.write_text(f'#!/bin/sh\nprintf "%s\\n" "$1" > "{opened}"\n')
    opener.chmod(0o755)
    (applications / "dirlane-test-viewer.desktop").write_text(
        f"[Desktop Entry]\nName=Test Viewer\nType=Application\nExec={opener} %f\nMimeType=text/plain;\n"
    )
    (Path(os.environ["XDG_CONFIG_HOME"]) / "mimeapps.list").write_text(
        "[Added Associations]\ntext/plain=dirlane-test-viewer.desktop;\n"
    )
    a = start(BIN, source)
    first = window("Dirlane")
    wait_for(lambda: status()["location"] == str(source), "First window")
    ctl("view", "compact")
    ctl("sort", "modified", "desc")
    drag(first, (224, 280), (264, 280))
    wait_for(lambda: status()["sidebarWidth"] == 264, "Resize left sidebar")
    (source / "delete-me.txt").write_text("discard")
    (source / ".also-delete").touch()
    (source / "discard-folder").mkdir()
    (source / "discard-folder" / "file.txt").write_text("nested")
    (source / "discard-folder" / "link").symlink_to(home / "report.txt")
    wait_for(lambda: status()["visible"] == 2, "Purge fixtures visible")
    ctl("select", "delete-me.txt")
    wait_for(lambda: status()["inspector"], "Show single-item inspector")
    drag(first, (854, 280), (814, 280))
    wait_for(lambda: status()["inspectorWidth"] == 306, "Resize inspector")
    click(first, 1040, 79)
    click(first, 962, 254)
    key(first, "Down", "Return")
    wait_file(opened)
    assert opened.read_text().strip() == str(source / "delete-me.txt"), "Inspector alternative app"
    click(first, 1070, 360, 3)
    key(first, "Escape")
    wait_for(lambda: not status()["selected"], "Right click on the inspector opened a context menu")
    ctl("select", "delete-me.txt")
    key(first, "F4")
    assert not status()["inspector"]
    ctl("select", "discard-folder")
    assert status()["inspector"], "Automatic mode did not resume after selection changed"
    ctl("go", str(sibling))
    wait_for(lambda: status()["location"] == str(sibling), "Open another folder")
    assert status()["view"] == "details" and status()["sort"] == "name" and not status()["descending"]
    run(BIN, "--reuse", source)
    wait_for(lambda: status()["location"] == str(source), "Reuse controlling window")
    assert windows() == {first}
    assert status()["view"] == "compact" and status()["sort"] == "modified" and status()["descending"]
    b = start(BIN, sibling)
    second = wait_for(lambda: next(iter(windows() - {first}), None), "Open a second window")
    assert status()["location"] == str(source)
    click(second, 1055, 26)
    key(second, *["Down"] * 7, "Return")
    assert not saved_state().getboolean("layout", "auto-inspector")
    key(second, "ctrl+n")
    third = wait_for(lambda: next(iter(windows() - {first, second}), None), "New window shortcut")
    key(second, "ctrl+l", "ctrl+w")
    assert b.wait(timeout=5) == 0
    assert windows() == {first, third}
    ctl("action", "hidden")
    ctl("select", "delete-me.txt", ".also-delete", "discard-folder")
    ctl("action", "trash")
    wait_for(lambda: not list(source.iterdir()), "Move purge fixtures to Trash")
    ctl("go", "trash:///")
    wait_for(lambda: status()["location"] == "trash:///" and len(rows()) >= 2, "Read Trash")
    payload = Path(os.environ["XDG_DATA_HOME"]) / "Trash" / "files"
    info = payload.parent / "info"
    item = str(payload / "delete-me.txt")
    ctl("select", item)
    item_y = 103 + 30 * next(i for i, row in enumerate(rows()) if row["path"] == item)
    click(first, 300, item_y, 3)
    key(first, "Up", "Return", "Escape")
    assert Path(item).is_file(), "Cancel deleted the selected item"
    click(first, 300, item_y, 3)
    key(first, "Up", "Return")
    click(first, 714, 392)
    wait_for(lambda: not Path(item).exists(), "Delete permanently must be the last Trash menu action")
    wait_for(lambda: not (info / "delete-me.txt.trashinfo").exists(), "Remove trash metadata")
    if not status()["hidden"]:
        ctl("action", "hidden")
    expected = {str(payload / "discard-folder"), str(payload / ".also-delete")}
    known = {r["path"] for r in rows()}
    click(first, 922, 27)
    key(first, "Escape")
    assert (payload / "discard-folder").is_dir(), "Cancel emptied Trash"
    # The host may have mounted volumes with unrelated trash. Only confirm an isolated Trash.
    if known == expected and status()["visible"] == len(expected):
        ctl("search", "discard-folder")
        click(first, 922, 27)
        click(first, 714, 392)
        wait_for(lambda: not list(payload.iterdir()) and not list(info.iterdir()), "Empty all Trash, including filtered entries")
        assert (home / "report.txt").is_file(), "Purge followed a symlink"
    key(first, "ctrl+w")
    assert a.wait(timeout=5) == 0
    wait_for(lambda: status()["location"] == str(sibling), "Surviving window took over the command socket")
    assert third in windows()
    assert status()["sidebarWidth"] == 264 and status()["inspectorWidth"] == 306
    assert [p["name"] for p in json.loads(ctl("favorites"))][:3] == ["Camera", "Home", "Trash"]
    assert not status()["autoInspector"], "Automatic inspector preference did not persist"
    ctl("quit")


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
    proc = start(BIN, "pick", "--title", "Cancel save", "--save", "export.txt", "--from", home, stdout=sp.PIPE)
    win = window("Cancel save")
    key(win, "ctrl+w")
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
            test_windows_and_trash(home)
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
