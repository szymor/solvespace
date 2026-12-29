#!/usr/bin/env python3
"""MCP server that lets an AI client control a running SolveSpace window.

The client starts this and talks to it over stdio. It passes each request on
to SolveSpace over a local socket; everything else happens in src/mcp.cpp.
Needs Python 3.10 and the `mcp` package, version 2.
"""

import json
import os
import socket
import tempfile
import threading
import time

from mcp.server.mcpserver import Image, MCPServer
from mcp.server.mcpserver.exceptions import ToolError

INSTRUCTIONS = """\
Controls the SolveSpace parametric CAD window that the user has open. The user
sees every change, and can undo it. You share one selection, active group and
view with them.

A sketch is a list of groups. You draw in a sketch group, constrain what you
drew, then make a solid from it with a new group, like an extrusion. IDs are
g.. for groups, r.. for requests (what was drawn), e.. for entities (points,
lines, faces, ...) and c.. for constraints. A request's ID also means its main
entity. Coordinates are in mm; the values of dimensions are in the user's
units, which `describe` gives.

How to do things:
- Most features work on a selection, so give `command` the IDs to select. For
  example, command 'distance_diameter' with two points, then `set` the value of
  the constraint that it created.
- To extrude: draw a closed contour in a sketch group, then command 'extrude'.
  Its depth is not a setting: `describe` the new group, and constrain the
  distance between a point and its copy.
- Make a hole by drawing on a face in a new group (command
  'sketch_in_new_workplane' with a point and a normal), extruding that, and choosing
  'difference' for the new group in the `panel`.
- `panel` is for whatever the menus lack: how a group combines with the solid,
  active and hidden groups, colors, styles, parameters and the configuration.
- A dimension can be an expression like 'width/2'. New names in it become
  parameters.
- If a reply says `still_working`, use `wait` until you get the result.
- Check `problems` in the replies, and `render` to see the result.
"""

mcp = MCPServer("solvespace", instructions=INSTRUCTIONS)


def socket_path():
    return os.path.join(os.environ.get("XDG_RUNTIME_DIR", ""), "solvespace-mcp.sock")


# Where SolveSpace last said that it saved a backup of the unsaved changes
backup = None


def escape(value):
    return value.replace("\\", "\\\\").replace("\t", "\\t").replace("\n", "\\n")


# How long to wait for a reply, in seconds. Clients often give up after a
# minute; and then they, and the user, wouldn't know what has happened.
TIME_LIMIT = 30

# Tools are called from several threads, but SolveSpace does one thing at a time.
lock = threading.Lock()
# The request that SolveSpace is still working on, if it is over the time limit
running = None


class Request:
    def __init__(self, action, args, finish):
        self.action = action
        self.finish = finish
        self.start = time.monotonic()
        self.reply = b""
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self.socket.connect(socket_path())
        except OSError:
            self.socket.close()
            raise ToolError(
                "SolveSpace is not reachable. Ask the user to open it, and to turn on 'allow "
                "control by AI clients (MCP)' in Edit -> Configuration.") from None
        line = "\t".join([action] + [f"{k}={escape(str(v))}" for k, v in args.items()
                                     if v is not None]) + "\n"
        try:
            self.socket.sendall(line.encode())
        except OSError:
            pass  # There won't be a reply.

    def still_working(self):
        return (f"SolveSpace is still working on '{self.action}', after "
                f"{time.monotonic() - self.start:.0f} s, which is normal for a complicated "
                "model. Its window doesn't respond meanwhile.")

    def receive(self):
        """Whether we got the whole reply within the time limit"""
        deadline = time.monotonic() + TIME_LIMIT
        while (left := deadline - time.monotonic()) > 0:
            self.socket.settimeout(left)
            try:
                chunk = self.socket.recv(65536)
            except TimeoutError:
                break
            except OSError:
                chunk = b""
            if not chunk:
                self.socket.close()
                return True
            self.reply += chunk
        return False

    def result(self):
        global backup
        # It is cut short if SolveSpace exits while sending it.
        if not self.reply.endswith(b"\n"):
            error = "SolveSpace closed the connection without a reply; it has exited or crashed."
            if backup:
                error += (f" The unsaved changes, from shortly before this, are in {backup}. "
                          "Tell the user, since they may want to rename or copy that file.")
            raise ToolError(error)
        result = json.loads(self.reply)
        backup = result.pop("backup", backup)
        if not result.pop("ok"):
            raise ToolError(json.dumps(result, ensure_ascii=False))
        return self.finish(result)


def finish_running():
    """Get the result of the running request, or say that it needs more time."""
    global running
    if not running.receive():
        return {"still_working": running.still_working() + " Use `wait` to get the result."}
    request, running = running, None
    return request.result()


def call(action, finish=lambda result: result, **args):
    """Send a request to SolveSpace, leaving out arguments that are None; and
    return what `finish` makes of the reply.
    Failures are ToolErrors, since the client sees the text of only those."""
    global running
    with lock:
        if running:
            raise ToolError("This was not done. " + running.still_working() +
                            " Use `wait` to get the result of that first.")
        running = Request(action, args, finish)
        return finish_running()


def join(ids):
    return None if ids is None else ",".join(ids)


def format_point(point):
    return ",".join(repr(float(x)) for x in point)


@mcp.tool(structured_output=False)
def describe(group: str | None = None, types: list[str] | None = None,
             near: list[float] | None = None, start: int | None = None,
             ids: list[str] | None = None) -> dict:
    """Describe the open sketch: its groups, and the entities, constraints and
    parameters in one of them (the active group, unless you give another's ID).
    Also gives the selection, view, file and units.

    Entities are listed by type, then ID. Curves include their points, which
    aren't listed again. Long lists are cut short; `omitted` counts the rest.
    To see more of them, or only what you need:

    types: only these, and more of each: 'line', 'arc', 'circle', 'spline',
      'closed_spline', 'text', 'image', 'workplane', 'face', 'normal', 'point'
      (all of the points) or 'constraint'.
    near: list the entities nearest to this point first.
    start: skip this many of each type.
    ids: describe just these, from any group, and ignore the rest."""
    return call("describe", group=group, types=join(types or None),
                near=format_point(near) if near else None, start=start,
                ids=join(ids or None))


@mcp.tool(structured_output=False)
def render(view: str = "isometric") -> Image | dict:
    """Get an image of the model. The view is 'isometric', 'top', 'bottom',
    'left', 'right', 'front' or 'back', which fit the whole model, or 'current'
    for what the user sees. The front is the XY plane. This doesn't change the
    user's view."""
    directory = tempfile.TemporaryDirectory()
    path = os.path.join(directory.name, "view.png")

    def finish(result):
        with directory, open(path, "rb") as f:
            return Image(data=f.read(), format="png")
    return call("render", finish, view=view, path=path)


@mcp.tool(structured_output=False)
def wait() -> Image | dict:
    """Get the result of a request for which the reply was `still_working`. If
    SolveSpace needs even more time, then this gives the same reply again."""
    with lock:
        if not running:
            raise ToolError("SolveSpace isn't working on anything; there is no result to get.")
        return finish_running()


@mcp.tool(structured_output=False)
def select(ids: list[str]) -> dict:
    """Select exactly these entities, requests and constraints, by ID, such as to
    show them to the user. An empty list clears the selection. For a command,
    rather give the IDs to that, since the user can change the selection too."""
    return call("select", ids=join(ids))


@mcp.tool(structured_output=False)
def command(name: str | None = None, ids: list[str] | None = None,
            path: str | None = None, overwrite: bool = False,
            answer: str | None = None) -> dict:
    """Run a menu command, such as 'extrude', 'horizontal', 'undo' or 'save'.
    Call this without a name to list all of them.

    ids: what to select first, by ID, for the many commands that work on the
      selection. If it doesn't suit the command, the error says what would.
      Without this, they use whatever is selected.
    path: absolute path, for commands that open, link, import, save or export
      a file. The extension determines the format.
    overwrite: allow replacing an existing file at that path.
    answer: 'yes', 'no' or 'cancel', if the command asks something.

    'new', 'open' and 'exit' need the changes to be saved first; only the user
    can discard them."""
    return call("command", name=name, ids=join(ids), path=path, overwrite=int(overwrite),
                answer=answer)


@mcp.tool(structured_output=False)
def add(type: str, points: list[list[float]], radius: float | None = None,
        text: str | None = None, path: str | None = None,
        construction: bool = False, ids: list[str] | None = None) -> dict:
    """Draw in the active group. Points are [u, v] in the active workplane, or
    [x, y, z]; both in mm. The types, with their points, are:

    point: 1. line: 2 or more, for joined lines; repeat the first to close it.
    rectangle: 2 opposite corners. circle: center, and give the radius.
    arc: center, start, end, anticlockwise.
    spline: start, its handle, any points between, handle of the end, end.
    closed_spline: 3 or more. workplane: origin; it faces the user's view.
    text, image: top left, bottom left; give the text, or path of a PNG file.
    comment, relation: 1, and give the text; a relation is an equation between
    parameters, like 'w*h = 400'.
    spline_point: 1, to add to a spline; give its ID in ids.

    This only places things; add constraints to fix their size and position."""
    return call("add", type=type, points=";".join(format_point(p) for p in points),
                radius=radius, text=text, path=path, construction=int(construction),
                ids=join(ids))


@mcp.tool(structured_output=False)
def set(id: str, value: str | float | list[float] | list[list[float]]) -> dict:
    """Change something by its ID. A dimension takes a number or expression; a
    comment or relation, its text; a circle, its radius; a point, coordinates
    to move to, as far as constraints let it; and a normal in 3d, two vectors,
    its right and up directions."""
    if isinstance(value, list):
        if value and isinstance(value[0], list):
            value = ";".join(format_point(p) for p in value)
        else:
            value = format_point(value)
    return call("set", id=id, value=value)


@mcp.tool(structured_output=False)
def panel(click: str | None = None, text: str | None = None,
          ids: list[str] | None = None) -> dict:
    """Read the property browser, which describes the selection if there is one,
    or else shows a page such as the list of groups. Links look like {5:label}.

    click: the link to follow: all of the text between its braces, like
      '5:label', from the last panel you read. Gives the panel that results.
      If the panel has changed since you read it, then this does nothing but
      give you the new one.
    text: new value, if the link edits something (like [change] or [edit]).
    ids: what to select first, by ID, to read about that; not with click."""
    return call("panel", click=click, text=text, ids=join(ids))


if __name__ == "__main__":
    mcp.run()
