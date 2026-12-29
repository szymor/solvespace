#!/usr/bin/env python3
"""End-to-end test of the control by AI clients, in src/mcp.cpp.

Usage: mcp_test.py <path to the solvespace executable> [test...]

Runs SolveSpace in a virtual display (Xvfb), with its own settings and socket,
so it doesn't touch a SolveSpace that the user has open.
"""

import asyncio
import base64
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import zlib
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.join(ROOT, "python", "solvespace_mcp.py")
sys.path.insert(0, os.path.dirname(SERVER))

import solvespace_mcp as ss  # noqa: E402
from mcp.server.mcpserver.exceptions import ToolError  # noqa: E402

work = None
program = None
start_program = None
crash = None


def fails(match, function, *args, **kwargs):
    try:
        function(*args, **kwargs)
    except ToolError as e:
        assert re.search(match, str(e)), f"{match!r} not in {e}"
        return
    raise AssertionError(f"expected failure: {match}")


def new():
    if ss.describe()["unsaved"]:
        ss.command("save_as", path=os.path.join(work, "discarded.slvs"), overwrite=True)
    ss.command("new")


def created(reply, kind):
    return [i for i in reply.get("created", []) if i[0] == kind]


def entities(type, group=None):
    """All of the entities of a type, a page at a time"""
    found = []
    while True:
        reply = ss.describe(group, types=[type], start=len(found))
        for id, e in reply["entities"].get(type, {}).items():
            if type == "point":
                e = {"at": e}
            elif type not in ("normal", "face"):
                e = dict(e, points=list(e["points"]))
            else:
                e = {"is": e}
            found.append(dict(e, id=id))
        if type not in reply.get("omitted", {}):
            return found


def point_at(*xyz):
    for e in entities("point"):
        if all(abs(a - b) < 1e-4 for a, b in zip(e["at"], xyz)):
            return e["id"]
    raise AssertionError(f"no point at {xyz}: {entities('point')}")


def dimension(ids, value, command="distance_diameter"):
    ss.select(ids)
    constraint, = created(ss.command(command), "c")
    reply = ss.set(constraint, value)
    assert "problems" not in reply, reply
    return constraint


def click(label, text=None):
    """Follow the first link in the panel whose text matches label."""
    shown = ss.panel()["panel"]
    for link in re.findall(r"\{(\d+:[^}]*)\}", shown):
        if re.search(label, link):
            return ss.panel(link, text)["panel"]
    raise AssertionError(f"no link {label!r} in {shown}")


def volume():
    """The volume of the solid, in mm^3, to the few digits that are shown"""
    message, = ss.command("measure_volume")["messages"]
    value, unit = re.search(r"([\d.]+) (mm|cm)³", message).groups()
    return float(value) * {"mm": 1, "cm": 1000}[unit]


def is_near(value, expected):
    assert abs(value - expected) < 0.005 * expected, f"{value}, not {expected}"


def bright_pixels(png):
    """The fraction of the pixels in a PNG that aren't close to black"""
    assert png[:8] == b"\x89PNG\r\n\x1a\n"
    data, at, size = b"", 8, None
    while at < len(png):
        length, kind = struct.unpack(">I4s", png[at:at + 8])
        chunk = png[at + 8:at + 8 + length]
        if kind == b"IHDR":
            width, height, depth, color = struct.unpack(">IIBB", chunk[:10])
            assert depth == 8 and color in (2, 6)
            size = 3 if color == 2 else 4
        elif kind == b"IDAT":
            data += chunk
        at += length + 12
    data = zlib.decompress(data)
    stride = width * size
    above, bright = bytearray(stride), 0
    for y in range(height):
        start = y * (stride + 1)
        kind, row = data[start], bytearray(data[start + 1:start + 1 + stride])
        for i in range(stride):
            left = row[i - size] if i >= size else 0
            corner = above[i - size] if i >= size else 0
            p = left + above[i] - corner
            row[i] = (row[i] + (0, left, above[i], (left + above[i]) // 2,
                                min((left, above[i], corner), key=lambda v: abs(p - v))
                                )[kind]) & 0xff
        bright += sum(max(row[i:i + 3]) > 60 for i in range(0, stride, size))
        above = row
    return bright / (width * height)


def picture(view):
    return bright_pixels(ss.render(view).data)


def test_bracket():
    """Build a plate with a hole, change it, export it, and load it again."""
    new()
    ss.add("rectangle", [[0, 0], [38, 21]])
    lines = entities("line")
    assert len(lines) == 4
    origin = [e["points"][0] for e in entities("workplane", "g1")][0]
    ss.select([point_at(0, 0, 0), origin])
    ss.command("on_point_curve_plane")
    width = dimension([lines[0]["id"]], 40)
    dimension([lines[1]["id"]], 20)
    assert ss.command("regenerate_all")["group"]["dof"] == 0

    extrude, = created(ss.command("extrude"), "g")
    side = next(e for e in entities("line")
                if abs(at(e["points"][0])[2] - at(e["points"][1])[2]) > 1e-6)
    depth = dimension([side["id"]], 5)
    assert ss.command("regenerate_all")["group"]["dof"] == 0
    is_near(volume(), 4000)

    # A hole through the plate
    ss.select([point_at(0, 0, 5), entities("normal")[0]["id"]])
    ss.command("sketch_in_new_workplane")
    circle, = created(ss.add("circle", [[10, 10]], radius=2), "r")
    dimension([circle], 6)
    hole, = created(ss.command("extrude"), "g")
    side = next(e for e in entities("line")
                if abs(at(e["points"][0])[2] - at(e["points"][1])[2]) > 1e-6)
    ss.select([])
    click("home")
    click(f"g00{hole[1:]}")
    shown = click("difference")
    assert re.search(r"\(x\) difference", shown), shown
    dimension([side["id"]], 5)
    hole_volume = 3.14159 * 3**2 * 5
    is_near(volume(), 4000 - hole_volume)

    # Changing an earlier dimension updates everything after it.
    assert "problems" not in ss.set(width, 50)
    is_near(volume(), 5000 - hole_volume)
    ss.command("undo")
    is_near(volume(), 4000 - hole_volume)

    step = os.path.join(work, "bracket.step")
    ss.command("export_surfaces", path=step)
    assert "ISO-10303-21" in open(step).read()
    fails("already exists", ss.command, "export_surfaces", path=step)
    ss.command("export_surfaces", path=step, overwrite=True)
    fails("needs a file", ss.command, "export_triangle_mesh")

    model = os.path.join(work, "bracket.slvs")
    ss.command("save_as", path=model)
    before = ss.describe("g2")
    new()
    assert len(ss.describe()["groups"]) == 2
    ss.command("open", path=model)
    after = ss.describe("g2")
    assert after["file"] == model and not after["unsaved"]
    assert after["constraints"] == before["constraints"]

    ss.call("render", view="isometric", path=os.path.join(work, "bracket.png"))
    assert picture("isometric") > 0.05

    # Link it into an assembly.
    new()
    ss.command("link_assemble", path=model)
    is_near(volume(), 4000 - hole_volume)


def at(id):
    return ss.describe(ids=[id])["entities"][id]["point"]


def test_shapes():
    new()
    ss.add("point", [[1, 2]])
    assert point_at(1, 2, 0)
    ss.add("line", [[0, 0], [10, 0], [10, 10], [0, 0]])
    assert len(entities("line")) == 3 and len(ss.describe()["constraints"]) == 3
    ss.add("arc", [[30, 0], [35, 0], [30, 5]])
    assert abs(entities("arc")[0]["radius"] - 5) < 1e-6
    ss.add("spline", [[0, 20], [5, 25], [10, 20], [15, 15], [20, 20]])
    assert len(entities("spline")[0]["points"]) == 5
    ss.add("closed_spline", [[0, 40], [10, 40], [10, 50], [0, 50]])
    ss.add("text", [[0, 70], [0, 60]], text="Tab\there")
    assert entities("text")[0]["text"] == "Tab\there"
    comment, = created(ss.add("comment", [[0, 80]], text="hello"), "c")
    ss.set(comment, 'a "quoted" \\ word')
    assert any(c.get("label") == 'a "quoted" \\ word' for c in ss.describe()["constraints"].values())
    ss.command("undo")
    ss.command("undo")
    assert comment not in ss.describe()["constraints"]

    # Spline points, which are otherwise only in the context menu
    ss.select([entities("spline")[0]["id"]])
    ss.add("spline_point", [[13, 18]])
    assert len(entities("spline")[0]["points"]) == 6
    ss.select([entities("spline")[0]["points"][2]])
    ss.command("remove_spline_point")
    assert len(entities("spline")[0]["points"]) == 5

    png = os.path.join(work, "image.png")
    ss.command("export_image", path=png)
    assert open(png, "rb").read(4) == b"\x89PNG"
    ss.add("image", [[50, 10], [50, 0]], path=png)
    assert entities("image")

    fails("only be drawn in a workplane|already", ss.add, "workplane", [[0, 0, 0]])
    ss.command("anywhere_in_3d")
    ss.add("workplane", [[0, 0, 9]])
    fails("need 3 coordinates", ss.add, "point", [[0, 0]])
    fails("only be drawn in a workplane", ss.add, "rectangle", [[0, 0, 0], [1, 1, 0]])


def test_values():
    new()
    line, = created(ss.add("line", [[0, 0], [10, 0]]), "r")
    c = dimension([line], "width")
    assert ss.describe()["parameters"] == [{"name": "width", "value": 10}]
    ss.add("relation", [[0, 5]], text="width = 2*height")
    names = {p["name"] for p in ss.describe()["parameters"]}
    assert names == {"width", "height"}
    count = len(ss.describe()["constraints"])
    fails("Not a valid relation", ss.add, "relation", [[0, 5]], text="width +")
    assert len(ss.describe()["constraints"]) == count
    ss.command("undo")
    assert len(ss.describe()["constraints"]) == count - 1

    circle, = created(ss.add("circle", [[5, 5]], radius=3), "r")
    ss.set(circle, 4)
    assert abs(entities("circle")[0]["radius"] - 4) < 1e-6
    center = entities("circle")[0]["points"][0]
    ss.set(center, [7, 8])
    assert max(abs(a - b) for a, b in zip(at(center), [7, 8, 0])) < 1e-6

    fails("is not a valid|Not a valid|expression", ss.set, c, "2 +")
    fails("no entity", ss.set, "e123456", 1)
    fails("no value", ss.set,
          created(select_and("horizontal", [line]), "c")[0], 1)

    # Constraints that can't all be satisfied are reported.
    a, b = entities("line")[0]["points"]
    ss.select([a, b])
    other, = created(ss.command("distance_diameter"), "c")
    ss.set(c, 10)
    reply = ss.set(other, 20)
    assert reply["problems"][0]["remove_one_of"], reply


def select_and(command, ids):
    ss.select(ids)
    return ss.command(command)


def test_panel():
    new()
    ss.command("configuration")
    shown = ss.panel()["panel"]
    assert "[x]  allow control by AI clients (MCP)" in shown, shown
    line = next(i for i, l in enumerate(shown.splitlines()) if "autosave interval" in l)
    link = re.search(r"\{(\d+:[^}]*)\}", shown.splitlines()[line + 1]).group(1)
    fails("edits a value", ss.panel, link)
    assert "   7 " in ss.panel(link, "7")["panel"]
    # An icon
    icon = re.search(r"\{(\d+:(\w+) workplanes from[^}]*)\}", ss.panel()["panel"])
    after = ss.panel(icon.group(1))["panel"]
    assert re.search(r"\{\d+:(\w+) workplanes from", after).group(1) != icon.group(2)
    click("workplanes from")


def test_panel_changes():
    """A link that was read earlier must not do something else now."""
    new()
    ss.add("circle", [[0, 0]], radius=5)
    ss.command("extrude")
    ss.command("step_translating")
    pages = {}
    for group in ("g003", "g004"):
        click("home")
        pages[group] = click(group + "-")
        assert f"GROUP  {group}" in pages[group]
    delete = [re.search(r"\{(\d+:del)\}", page).group(1) for page in pages.values()]
    assert delete[0] == delete[1], "these look the same, which is what makes this dangerous"

    # The user goes to the other group; here, by a request that we don't read.
    ss.panel()
    ss.select([entities("line")[0]["id"]])
    fails("Nothing was clicked", ss.panel, delete[0])
    ss.select([])
    fails("Nothing was clicked", ss.panel, delete[0])
    assert len(ss.describe()["groups"]) == 4
    # The refusal gives the new panel, so now it can go ahead.
    ss.panel(delete[0])
    assert len(ss.describe()["groups"]) == 3

    ss.panel()
    for link in ("9999:x", "0", "0:something else", "x:home"):
        fails("no link", ss.panel, link)


def test_describe_size():
    new()
    for i in range(10):
        ss.add("rectangle", [[i * 10, 0], [i * 10 + 5, 5]])
    ss.command("extrude")
    ss.command("step_translating")
    reply = ss.describe()
    assert len(json.dumps(reply)) < 10000, len(json.dumps(reply))
    omitted = reply["omitted"]["line"]
    lines = entities("line")
    assert len(lines) == len({e["id"] for e in lines})
    assert len(lines) == omitted + len(reply["entities"]["line"]) > 300
    assert len(json.dumps(ss.describe(types=["line", "point"]))) < 20000

    # The nearest is first.
    target = at(lines[-1]["points"][0])
    nearest = next(iter(ss.describe(types=["point"], near=target)["entities"]["point"].values()))
    assert max(abs(a - b) for a, b in zip(nearest, target)) < 1e-6

    only = ss.describe("g2", types=["constraint"])
    assert only["entities"] == {} and "groups" not in only and only["constraints"]
    c = next(iter(only["constraints"]))
    assert ss.describe(ids=[c, "r4"])["constraints"][c] == only["constraints"][c]
    assert "line" in ss.describe(ids=["r4"])["entities"]["e40000"]
    fails("no type 'lines'", ss.describe, types=["lines"])


def test_commands_without_selection():
    every_command(False)


def test_commands_with_line():
    every_command(True)


def every_command(selected):
    """No command may crash, or leave something open for the user to finish."""
    commands = ss.command()["commands"]
    assert len(commands) == len({*commands}) > 90, commands
    new()
    line, = created(ss.add("line", [[0, 0], [10, 0]]), "r")
    for name in commands:
        if name in ("exit", "website_manual", "go_to_github_commit"):
            continue  # leaves, or opens a web browser
        try:
            if selected and any(e["id"] == line_id(line) for e in entities("line")):
                ss.select([line])
            ss.command(name, path=os.path.join(work, name), answer="no")
        except ToolError as e:
            assert not re.search("not reachable|without a reply|middle of something",
                                 str(e)), name
        ss.describe()


def line_id(request):
    return f"e{int(request[1:], 16) << 16:x}"


def test_render_keeps_view():
    new()
    empty = picture("current")
    ss.add("line", [[u, v] for v in range(-30, 30) for u in (-30, 30)])
    assert picture("current") > empty + 0.01
    before = ss.describe()
    ss.render("top")
    assert ss.describe() == before


def key(name):
    """Press a key in the main window, as the user would."""
    def xdotool(*args):
        return subprocess.run(["xdotool", *args], capture_output=True, text=True).stdout

    # Searching for the title itself fails, since it isn't all ASCII.
    window, = [w for w in xdotool("search", "--onlyvisible", "--name", ".*").split()
               if "(new sketch)" in xdotool("getwindowname", w)]
    subprocess.check_call(["xdotool", "windowfocus", "--sync", window, "key", name])
    time.sleep(0.3)


def test_busy_user():
    if not shutil.which("xdotool"):
        print("  (no xdotool, so not testing a busy user)")
        return
    new()
    ss.add("point", [[1, 1]])
    key("s")  # draw a line
    fails("middle of something", ss.add, "point", [[0, 0]])
    ss.describe()
    key("Escape")
    ss.add("point", [[0, 0]])
    key("ctrl+n")  # asks whether to save the changes
    fails("middle of something", ss.add, "point", [[0, 0]])


def wait_for(condition, seconds=10):
    deadline = time.time() + seconds
    while not condition():
        assert time.time() < deadline, "timed out"
        time.sleep(0.05)


def reachable():
    try:
        return bool(ss.describe())
    except ToolError:
        return False


def test_two_windows():
    new()
    ss.add("point", [[1, 1]])
    second = start_program()
    try:
        time.sleep(1.5)
        assert len(entities("point")) == 2, "the first window should still answer"
        # When the first one turns this off, the second takes over.
        ss.command("configuration")
        click_line("allow control by AI clients")
        wait_for(lambda: reachable() and len(entities("point")) == 1)
        # A window that crashed doesn't stop the next one from listening.
        second.kill()
        second.wait()
        assert os.path.exists(ss.socket_path()) and not reachable()
        second = start_program()
        wait_for(reachable)
    finally:
        second.kill()
        second.wait()


def click_line(label):
    line, = [l for l in ss.panel()["panel"].splitlines() if label in l]
    return ss.panel(re.search(r"\{(\d+:[^}]*)\}", line).group(1))


def test_stuck_clients():
    """Clients that don't finish what they send must not hold up anything."""
    def connect(data):
        s = socket.socket(socket.AF_UNIX)
        s.connect(ss.socket_path())
        s.sendall(data)
        return s
    new()
    stuck = [connect(b"descr") for i in range(20)]
    start = time.time()
    for i in range(3):
        ss.describe()
    assert time.time() - start < 0.8, time.time() - start
    # The latest ones can still finish; the oldest were dropped.
    stuck[-1].sendall(b"ibe\n")
    assert b'"ok":true' in stuck[-1].recv(65536)
    stuck[0].settimeout(5)
    assert stuck[0].recv(1) == b""
    # One that leaves without reading the reply
    connect(b"describe\n").close()
    # A reply that is too long to send at once
    slow = connect(b"command\tname=" + b"x" * 900000 + b"\n")
    time.sleep(0.3)
    ss.describe()
    reply = b""
    while chunk := slow.recv(65536):
        reply += chunk
    assert len(reply) > 900000 and json.loads(reply)["ok"] is False


def test_slow_requests():
    """As for a model that takes long to regenerate"""
    new()
    fails("isn't working on anything", ss.wait)
    ss.TIME_LIMIT = 0.3
    program.send_signal(signal.SIGSTOP)
    reply = ss.add("line", [[0, 0], [10, 0]])
    assert "still working on 'add'" in reply["still_working"]
    fails("not done.*still working on 'add'", ss.command, "undo")
    assert "still_working" in ss.wait()
    threading.Timer(0.2, program.send_signal, [signal.SIGCONT]).start()
    ss.TIME_LIMIT = 10
    assert created(ss.wait(), "r")
    assert len(entities("line")) == 1

    ss.TIME_LIMIT = 0.3
    program.send_signal(signal.SIGSTOP)
    assert "still_working" in ss.render()
    program.send_signal(signal.SIGCONT)
    ss.TIME_LIMIT = 10
    assert ss.wait().data.startswith(b"\x89PNG")

    # It might also crash meanwhile.
    ss.TIME_LIMIT = 0.3
    program.send_signal(signal.SIGSTOP)
    assert "still_working" in ss.describe()
    crash()
    fails("exited or crashed", ss.wait)
    fails("not reachable", ss.describe)


def test_command_with_ids():
    new()
    ss.add("line", [[0, 0], [10, 1]])
    ss.add("circle", [[30, 0]], radius=5)
    line, circle = entities("line")[0]["id"], entities("circle")[0]["id"]
    ss.select([circle])  # as if by the user
    assert created(ss.command("horizontal", [line]), "c")
    fails("no entity|There is no", ss.command, "horizontal", ["e999"])
    assert "CIRCLE" in ss.panel(ids=[circle])["panel"]
    assert "LINE SEGMENT" in ss.panel(ids=[line])["panel"]
    ss.panel(ids=[])
    assert ss.describe()["selection"] == []
    ss.add("spline", [[0, 20], [10, 30], [20, 30], [30, 20]])
    ss.add("spline_point", [[15, 28]], ids=[entities("spline")[0]["id"]])
    assert len(entities("spline")[0]["points"]) == 5


def test_no_redraw_between():
    """Requests can come faster than the window is drawn."""
    new()
    ss.add("rectangle", [[0, 0], [10, 10]])
    lines = entities("line")
    width = dimension([lines[0]["id"]], 10)
    dimension([lines[1]["id"]], 10)
    ss.command("extrude")
    side = next(e for e in entities("line")
                if abs(at(e["points"][0])[2] - at(e["points"][1])[2]) > 1e-6)
    dimension([side["id"]], 10)
    for i in range(30):
        ss.set(width, 20 + i)
        is_near(volume(), 100 * (20 + i))


def test_unsaved_changes():
    """Only the user can discard changes."""
    new()
    other = os.path.join(work, "other.slvs")
    ss.command("save_as", path=other)
    new()
    ss.add("point", [[1, 1]])
    for answer in (None, "yes", "no"):
        for name in ("new", "exit", "open"):
            fails("unsaved changes", ss.command, name, path=other, overwrite=True,
                  answer=answer)
    assert len(entities("point")) == 2


def test_backup_of_file():
    new()
    path = os.path.join(work, "part.slvs")
    ss.command("save_as", path=path)
    ss.add("point", [[1, 1]])
    assert not os.path.exists(path + "~")
    ss.add("point", [[2, 2]])
    assert ss.backup == path + "~" and os.path.exists(ss.backup)
    crash()
    fails("not reachable", ss.describe)
    second = start_program()
    try:
        wait_for(reachable)
        fails("There is a backup", ss.command, "open", path=path)
        ss.command("open", path=path, answer="yes")
        assert len(entities("point")) == 2  # with the origin
        ss.command("save")
        assert not os.path.exists(path + "~")
        ss.command("open", path=path)
        assert len(entities("point")) == 2
    finally:
        second.kill()
        second.wait()


def test_backup_of_untitled():
    new()
    ss.add("point", [[1, 1]])
    ss.add("point", [[2, 2]])
    first = ss.backup
    assert first.startswith(os.path.join(work, "cache")) and os.path.exists(first)
    new()  # saves it
    ss.add("point", [[3, 3]])
    assert not os.path.exists(first)
    ss.add("point", [[4, 4]])
    second_backup = ss.backup
    crash()
    second = start_program()
    try:
        wait_for(reachable)
        ss.command("open", path=second_backup)
        assert point_at(3, 3, 0)
        ss.add("point", [[5, 5]])
        ss.command("save")
        ss.command("new")
        ss.add("point", [[6, 6]])
        ss.add("point", [[7, 7]])
        assert os.path.exists(ss.backup)
        ss.command("save_as", path=os.path.join(work, "last.slvs"))
        try:
            ss.command("exit")
        except ToolError:
            pass
        assert second.wait(10) == 0
        assert not os.path.exists(ss.backup) and not os.path.exists(ss.socket_path())
    finally:
        second.kill()
        second.wait()


def test_spline_with_fewest_points():
    new()
    ss.add("closed_spline", [[0, 0], [10, 0], [5, 8]])
    ss.select([entities("closed_spline")[0]["points"][0]])
    fails("Select one point", ss.command, "remove_spline_point")
    ss.add("closed_spline", [[0, 20], [10, 20], [5, 28], [0, 28]])
    ss.select([entities("closed_spline")[1]["points"][0]])
    ss.command("remove_spline_point")
    assert [len(e["points"]) for e in entities("closed_spline")] == [3, 3]


def test_settings():
    """The settings are shown as they are, and can be changed both ways."""
    new()
    ss.command("configuration")
    label = "edit newly added dimensions"
    assert "[x]  " + label in ss.panel()["panel"]
    assert "[ ]  " + label in click_line(label)["panel"]
    assert "[ ]  " + label in ss.panel()["panel"]
    assert "[x]  " + label in click_line(label)["panel"]
    shown = ss.panel()["panel"].splitlines()
    line = next(i for i, l in enumerate(shown) if "animation speed" in l)
    assert shown[line + 1].split()[0] != "0"
    # Views change at once, whatever the speed.
    ss.command("nearest_isometric_view")
    assert abs(ss.describe()["view_up"][1] - 0.816) < 0.01


def test_over_stdio():
    new()
    asyncio.run(over_stdio(dict(os.environ)))


async def over_stdio(env):
    """Go through the server the way that a client does."""
    from mcp import ClientSession, StdioServerParameters, stdio_client
    server = StdioServerParameters(command=sys.executable, args=[SERVER], env=env)
    async with stdio_client(server) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            tools = {t.name for t in (await session.list_tools()).tools}
            assert tools == {"describe", "render", "wait", "select", "command", "add", "set",
                             "panel"}
            result = await session.call_tool("add", {"type": "circle", "points": [[0, 0]],
                                                     "radius": 5})
            assert json.loads(result.content[0].text)["created"], result
            for view in ("isometric", "current"):
                image = (await session.call_tool("render", {"view": view})).content[0]
                data = base64.b64decode(image.data)
                assert data[:4] == b"\x89PNG" and len(data) > 1000
                with open(os.path.join(work, f"{view}.png"), "wb") as f:
                    f.write(data)
            result = await session.call_tool("add", {"type": "circle", "points": [[0, 0]]})
            assert "radius" in result.content[0].text


def main():
    global work, program, start_program, crash
    executable = os.path.abspath(sys.argv[1])
    tests = {n[5:]: f for n, f in globals().items() if n.startswith("test_")}
    only = sys.argv[2:]
    if not only:
        # Run each test in its own SolveSpace, a few at a time.
        def run(name):
            return subprocess.run([sys.executable, __file__, executable, name],
                                  capture_output=True, text=True)
        with ThreadPoolExecutor(min(4, os.cpu_count())) as pool:
            results = list(pool.map(run, tests))
        for result in results:
            print(result.stdout + (result.stderr if result.returncode else ""), end="")
        sys.exit(any(result.returncode for result in results))

    with tempfile.TemporaryDirectory(prefix="ssmcp") as work:
        os.makedirs(os.path.join(work, "config", "solvespace"))
        with open(os.path.join(work, "config", "solvespace", "settings.json"), "w") as f:
            json.dump({"AllowMcp": True}, f)
        os.environ.pop("WAYLAND_DISPLAY", None)
        env = dict(XDG_RUNTIME_DIR=work, GDK_BACKEND="x11",
                   XDG_CONFIG_HOME=os.path.join(work, "config"),
                   XDG_CACHE_HOME=os.path.join(work, "cache"), LIBGL_ALWAYS_SOFTWARE="1")

        read, write = os.pipe()
        display = subprocess.Popen(["Xvfb", "-displayfd", str(write), "-screen", "0",
                                    "1280x960x24"], pass_fds=[write],
                                   stderr=subprocess.DEVNULL)
        os.close(write)
        env["DISPLAY"] = ":" + os.read(read, 16).decode().strip()
        log_path = os.path.join(work, "log")
        log = open(log_path, "w")
        os.environ.update(env)

        def start_program():
            return subprocess.Popen([executable], stdout=log, stderr=log)
        program = start_program()
        crashed = []

        def crash():
            crashed.append(True)
            program.kill()
            program.wait()
        failed = []
        try:
            deadline = time.time() + 20
            while not os.path.exists(ss.socket_path()):
                assert program.poll() is None and time.time() < deadline, open(log_path).read()
                time.sleep(0.05)
            assert os.stat(ss.socket_path()).st_mode & 0o777 == 0o600

            for name in only:
                start = time.time()
                try:
                    tests[name]()
                    print(f"  OK   {name} ({time.time() - start:.1f}s)")
                except Exception as e:
                    traceback.print_exc()
                    failed.append(name)
                    print(f"  FAIL {name}: {e}")
                if program.poll() is not None and not crashed:
                    print(f"SolveSpace exited with {program.returncode} in {name}")
                    print(open(log_path).read()[-3000:])
                    failed.append(name)
                    break
            keep = os.environ.get("MCP_TEST_KEEP")
            if keep:
                shutil.copytree(work, keep, dirs_exist_ok=True,
                                ignore=shutil.ignore_patterns("*.sock"))
        finally:
            program.terminate()
            display.terminate()
            program.wait()
            display.wait()
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
