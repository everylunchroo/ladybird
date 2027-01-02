#!/usr/bin/env python3
"""An MCP server (stdio) that lets an agent use the Ladybird browser with the user's profile.

It starts Ladybird's own WebDriver server (ladybird-driver) the first time a tool is called, and one browser with it.
That browser runs beside the one the user has open, with the same profile: the same sign-ins, bookmarks and extensions.
It has no window unless LADYBIRD_MCP_WINDOW=1. It cannot see the tabs of the user's own window.
A browser reads the profile's cookies only when it starts, so one left idle for 10 minutes is replaced by a fresh one on
the next call, and its tabs are gone. If a site looks signed out here, or the user has just signed in to it in their own
window, call refresh_sign_ins before asking them to sign in.

Environment:
    LADYBIRD_MCP_BIN           folder with ladybird-driver.exe (default: ..\\bin of an installed copy, then the build)
    LADYBIRD_MCP_PROFILE       name of the profile (default: developer)
    LADYBIRD_MCP_PROFILE_PATH  a self-contained profile folder instead, as the tests use
    LADYBIRD_MCP_WINDOW        1 to show the browser's window
    LADYBIRD_MCP_IDLE_SECONDS  how long the browser may be idle before the next call gets a fresh one (default: 600)
"""

import atexit
import ctypes
import json
import os
import pathlib
import subprocess
import sys
import time
import urllib.error
import urllib.request

PROTOCOL_VERSION = "2024-11-05"
REQUEST_TIMEOUT_IN_SECONDS = 180
CLOSE_TIMEOUT_IN_SECONDS = 10
IDLE_LIMIT_IN_SECONDS = float(os.environ.get("LADYBIRD_MCP_IDLE_SECONDS", "600"))
DEFAULT_TEXT_LIMIT = 20000
SNAPSHOT_LIMIT = 300
ELEMENT_KEY = "element-6066-11e4-a52e-4f735466cecf"
KEYS = {
    "Enter": "\ue007", "Tab": "\ue004", "Escape": "\ue00c", "Backspace": "\ue003", "Delete": "\ue017",
    "ArrowUp": "\ue013", "ArrowDown": "\ue015", "ArrowLeft": "\ue012", "ArrowRight": "\ue014",
    "Home": "\ue011", "End": "\ue010", "PageUp": "\ue00e", "PageDown": "\ue00f", "Space": " ",
}  # fmt: skip
MODIFIERS = {"ctrl": "\ue009", "shift": "\ue008", "alt": "\ue00a", "meta": "\ue03d"}
NAVIGATION = {"back": "/back", "forward": "/forward", "reload": "/refresh"}
MOST_KEY_REPEATS = 200
HERE = pathlib.Path(__file__).resolve().parent
# Next to an installed copy (Fork\\install.ps1 puts this file in <install>\\mcp and updates <install>\\current), or in the repository beside a build.
BIN_CANDIDATES = (HERE.parent / "current" / "bin", HERE.parent / "bin", HERE.parent.parent / "Build" / "release" / "bin")

# Gives every interactive element that can be seen a number, and tells what it is.
TEXT_SCRIPT = "const e = arguments[0] ? document.querySelector(arguments[0]) : document.body; return e?.innerText"
SNAPSHOT_SCRIPT = """
const wanted = 'a[href],button,input,textarea,select,summary,[role=button],[role=link],[role=tab],[role=menuitem],'
    + '[role=checkbox],[role=option],[role=textbox],[contenteditable=""],[contenteditable=true],[onclick]';
const elements = [];
let next = 1;
for (const element of document.querySelectorAll(wanted)) {
    const box = element.getBoundingClientRect();
    if (box.width === 0 || box.height === 0 || getComputedStyle(element).visibility === 'hidden') continue;
    element.setAttribute('data-lb-ref', next);
    const label = (element.getAttribute('aria-label') || element.innerText || element.value || element.placeholder
        || element.title || element.alt || '').trim().replace(/\\s+/g, ' ').slice(0, 80);
    const tag = element.tagName.toLowerCase() + (element.type ? ':' + element.type : '');
    const link = element.href ? ' -> ' + element.href.slice(0, 100) : '';
    elements.push('e' + next + ' ' + (element.getAttribute('role') || tag) + ' "' + label + '"' + link);
    if (next++ >= arguments[0]) break;
}
return elements.join('\\n');
"""


class ToolError(Exception):
    pass


class Job:
    """On Windows, holds a process and all that it starts. They end with the job, and so at the latest with this process."""

    def __init__(self, process):
        self.handle = None
        if os.name != "nt":
            return
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self.kernel32.CreateJobObjectW.restype = ctypes.c_void_p
        self.handle = ctypes.c_void_p(self.kernel32.CreateJobObjectW(None, None))
        # JOBOBJECT_EXTENDED_LIMIT_INFORMATION with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE in its LimitFlags.
        information = (ctypes.c_byte * 144)()
        ctypes.c_uint32.from_buffer(information, 16).value = 0x2000
        if not (
            self.kernel32.SetInformationJobObject(self.handle, 9, information, len(information))
            and self.kernel32.AssignProcessToJobObject(self.handle, ctypes.c_void_p(int(process._handle)))
        ):
            process.kill()
            error = ctypes.WinError(ctypes.get_last_error())
            raise ToolError(f"The WebDriver server could not be put in a job: {error}")

    def is_empty(self):
        # ActiveProcesses of JOBOBJECT_BASIC_ACCOUNTING_INFORMATION.
        information = (ctypes.c_byte * 48)()
        self.kernel32.QueryInformationJobObject(self.handle, 1, information, len(information), None)
        return ctypes.c_uint32.from_buffer(information, 40).value == 0

    def end(self, patience):
        """Ends what is left in the job after so many seconds."""
        if self.handle is None:
            return
        deadline = time.monotonic() + patience
        while not self.is_empty() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.kernel32.TerminateJobObject(self.handle, 1)
        self.kernel32.CloseHandle(self.handle)
        self.handle = None


class Browser:
    """One WebDriver session, started when it is first needed."""

    def __init__(self):
        self.driver = None
        self.job = None
        self.port = None
        self.session = None
        self.tabs = {}
        self.last_tab_number = 0
        self.last_used = 0

    def start(self):
        folder = os.environ.get("LADYBIRD_MCP_BIN")
        folders = [pathlib.Path(folder)] if folder else BIN_CANDIDATES
        binary = next((f / "ladybird-driver.exe" for f in folders if (f / "ladybird-driver.exe").exists()), None)
        if binary is None:
            raise ToolError(f"ladybird-driver.exe was not found in {[str(f) for f in folders]}")
        command = [str(binary), "-l", "127.0.0.1", "-p", "0", "--force-cpu-painting"]
        if os.environ.get("LADYBIRD_MCP_PROFILE_PATH"):
            command += ["--profile-path", os.environ["LADYBIRD_MCP_PROFILE_PATH"]]
        else:
            command += ["--profile", os.environ.get("LADYBIRD_MCP_PROFILE", "developer")]
        if os.environ.get("LADYBIRD_MCP_WINDOW") != "1":
            command.append("--headless")
        self.driver = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.job = Job(self.driver)
        listening = self.driver.stdout.readline().decode().strip()
        if not listening.startswith("Listening on "):
            raise ToolError(f"The WebDriver server did not start: {listening!r}")
        self.port = int(listening.rsplit(":", 1)[1])
        self.session = self.request("POST", "/session", {"capabilities": {}}, in_session=False)["sessionId"]

    def stop(self):
        if self.driver is None:
            return
        patience = 0
        try:
            # request() restarts a browser that has ended, so it must not be asked to end one.
            if self.session and self.driver.poll() is None:
                self.request("DELETE", "")
                patience = CLOSE_TIMEOUT_IN_SECONDS
        except ToolError:
            pass
        self.driver.kill()
        # A browser whose driver has ended is still open, and only the job can end it.
        if self.job:
            self.job.end(patience)
        self.driver, self.job, self.session, self.tabs = None, None, None, {}

    def replace_if_idle(self):
        """Another browser on this profile may have renewed a sign-in since this one read the cookies."""
        # shortcut: a browser that is never idle keeps its old cookies until refresh_sign_ins; upgrade when CookieJar
        # re-reads the database.
        if self.driver is not None and time.monotonic() - self.last_used > IDLE_LIMIT_IN_SECONDS:
            self.stop()

    def request(self, method, path, body=None, in_session=True):
        if in_session and (self.driver is None or self.driver.poll() is not None):
            self.stop()
            self.start()
        url = f"http://127.0.0.1:{self.port}" + (f"/session/{self.session}" if in_session else "") + path
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(url, method=method, data=data, headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=REQUEST_TIMEOUT_IN_SECONDS) as response:
                return json.loads(response.read())["value"]
        except urllib.error.HTTPError as error:
            value = json.loads(error.read() or b"{}").get("value", {})
            raise ToolError(f"{value.get('error', error.code)}: {value.get('message', '')}") from error
        except (urllib.error.URLError, TimeoutError, ConnectionError) as error:
            raise ToolError(f"The browser did not answer: {error}") from error

    def tab_ids(self):
        """The numbers of the open tabs. A number is never used again, not even after a restart of the browser."""
        handles = self.request("GET", "/window/handles")
        self.tabs = {number: handle for number, handle in self.tabs.items() if handle in handles}
        for handle in handles:
            if handle not in self.tabs.values():
                self.last_tab_number += 1
                self.tabs[self.last_tab_number] = handle
        return self.tabs

    def use_tab(self, number):
        if number is None:
            return
        tabs = self.tab_ids()
        if number not in tabs:
            raise ToolError(f"There is no tab {number}. Open tabs: {sorted(tabs)}")
        self.request("POST", "/window", {"handle": tabs[number]})

    def script(self, source, *arguments):
        return self.request("POST", "/execute/sync", {"script": source, "args": list(arguments)})


BROWSER = Browser()


def selector_of(arguments, default=None):
    """The CSS selector of the element a call names: by its ref from snapshot (e7), or by a selector."""
    reference = str(arguments.get("ref") or "").removeprefix("e")
    if reference and not reference.isdigit():
        raise ToolError(f"{arguments['ref']!r} is not a ref from snapshot, such as e7")
    selector = f'[data-lb-ref="{reference}"]' if reference else arguments.get("selector", default)
    if not selector:
        raise ToolError("Give a ref from snapshot, or a selector")
    return selector


def element_of(arguments, default=None):
    found = BROWSER.request("POST", "/element", {"using": "css selector", "value": selector_of(arguments, default)})
    return found[ELEMENT_KEY]


def where(arguments=None):
    return f"{BROWSER.request('GET', '/title')} | {BROWSER.request('GET', '/url')}"


def list_tabs(arguments):
    current = BROWSER.request("GET", "/window") if BROWSER.tab_ids() else None
    lines = []
    for number, handle in sorted(BROWSER.tabs.items()):
        BROWSER.request("POST", "/window", {"handle": handle})
        lines.append(f"{number}{' (active)' if handle == current else ''}: {where()}")
    if current:
        BROWSER.request("POST", "/window", {"handle": current})
    return "\n".join(lines)


def open_tab(arguments):
    handle = BROWSER.request("POST", "/window/new", {"type": "tab"})["handle"]
    BROWSER.request("POST", "/window", {"handle": handle})
    if arguments.get("url"):
        BROWSER.request("POST", "/url", {"url": arguments["url"]})
    number = next(number for number, known in BROWSER.tab_ids().items() if known == handle)
    return f"tab {number}: {where()}"


def navigate(arguments):
    BROWSER.use_tab(arguments.get("id", arguments.get("tab")))
    if arguments.get("url"):
        BROWSER.request("POST", "/url", {"url": arguments["url"]})
    elif arguments.get("action") in NAVIGATION:
        BROWSER.request("POST", NAVIGATION[arguments["action"]], {})
    else:
        raise ToolError("Give a url, or an action: back, forward or reload")
    return where()


def close_tabs(arguments):
    for number in arguments["ids"]:
        BROWSER.use_tab(number)
        BROWSER.request("DELETE", "/window")
    remaining = BROWSER.tab_ids()
    if remaining:
        BROWSER.request("POST", "/window", {"handle": remaining[max(remaining)]})
    return f"open tabs: {sorted(remaining)}"


def refresh_sign_ins(arguments):
    current = BROWSER.request("GET", "/window") if BROWSER.tab_ids() else None
    addresses = []
    for handle in sorted(BROWSER.tabs.values(), key=lambda handle: handle == current):
        BROWSER.request("POST", "/window", {"handle": handle})
        addresses.append(BROWSER.request("GET", "/url"))
    BROWSER.stop()
    failed = []
    for address in addresses:
        if address == "about:blank":
            continue
        try:
            open_tab({"url": address})
        except ToolError as error:
            failed.append(f"could not reopen {address}: {error}")
    return "\n".join([list_tabs({}), *failed])


def page_text(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    text = BROWSER.script(TEXT_SCRIPT, arguments.get("selector")) or ""
    limit = arguments.get("limit", DEFAULT_TEXT_LIMIT)
    return text[:limit] + (f"\n[cut: {len(text) - limit} more characters]" if len(text) > limit else "")


def snapshot(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    return where() + "\n" + (BROWSER.script(SNAPSHOT_SCRIPT, SNAPSHOT_LIMIT) or "(nothing to click or fill)")


def click(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    BROWSER.request("POST", f"/element/{element_of(arguments)}/click", {})
    return "clicked"


def type_text(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    named = arguments.get("ref") or arguments.get("selector")
    element = element_of(arguments) if named else BROWSER.request("GET", "/element/active")[ELEMENT_KEY]
    if arguments.get("clear"):
        BROWSER.request("POST", f"/element/{element}/clear", {})
    text = arguments["text"].replace("\n", KEYS["Enter"]) + (KEYS["Enter"] if arguments.get("submit") else "")
    BROWSER.request("POST", f"/element/{element}/value", {"text": text})
    return "typed"


def upload_file(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    missing = [path for path in arguments["paths"] if not pathlib.Path(path).is_file()]
    if missing:
        raise ToolError(f"There is no file {missing[0]}")
    element = element_of(arguments, default="input[type=file]")
    BROWSER.request("POST", f"/element/{element}/value", {"text": "\n".join(arguments["paths"])})
    return "files chosen"


def press_key(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    key = arguments["key"]
    codes = [MODIFIERS[name] for name in arguments.get("modifiers", [])] + [KEYS.get(key, key)]
    actions = [{"type": "keyDown", "value": code} for code in codes]
    actions += [{"type": "keyUp", "value": code} for code in reversed(codes)]
    actions *= max(1, min(arguments.get("repeat", 1), MOST_KEY_REPEATS))
    BROWSER.request("POST", "/actions", {"actions": [{"type": "key", "id": "keyboard", "actions": actions}]})
    BROWSER.request("DELETE", "/actions")
    return "pressed"


def eval_page(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    result = BROWSER.script("return (async () => {\n" + arguments["code"] + "\n})()")
    return result if isinstance(result, str) else json.dumps(result, ensure_ascii=False)


def scroll(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    return f"scrolled to y={BROWSER.script('window.scrollBy(0, arguments[0]); return scrollY;', arguments['pixels'])}"


def screenshot(arguments):
    BROWSER.use_tab(arguments.get("tab"))
    return {"type": "image", "data": BROWSER.request("GET", "/screenshot"), "mimeType": "image/png"}


TAB = {"tab": {"type": "integer", "description": "Tab id from list_tabs. Omit for the active tab."}}
TARGET = {
    "ref": {"type": "string", "description": "Element ref from snapshot, for example e7."},
    "selector": {"type": "string", "description": "CSS selector, used when no ref is given."},
}
TEXT = {"type": "string"}


def tool(handler, description, properties=None, required=()):
    schema = {"type": "object", "properties": properties or {}, "required": list(required)}
    return {"handler": handler, "description": description, "inputSchema": schema}


# The names and arguments are those of the server that drove the browser the user had before, so that the notes and
# scheduled tasks written for it carry over.
TOOLS = {
    "list_tabs": tool(list_tabs, "List the tabs of the agent's Ladybird browser: id, title, URL."),
    "open_tab": tool(open_tab, "Open a new tab, load the URL in it, and make it the active tab.", {"url": TEXT}),
    "navigate": tool(
        navigate,
        "Load a URL in a tab, or go back, forward or reload. Waits for the load.",
        {"url": TEXT, "action": {"type": "string", "enum": list(NAVIGATION)}, "id": TAB["tab"]},
    ),
    "close_tabs": tool(close_tabs, "Close tabs.", {"ids": {"type": "array", "items": {"type": "integer"}}}, ["ids"]),
    "refresh_sign_ins": tool(
        refresh_sign_ins,
        "Restart the agent's browser so that it has the sign-ins of the user's own window, and reopen its tabs. Use it "
        "when a site the user is signed in to looks signed out here. Tabs get new ids, and forms and uploads in "
        "progress are lost, also those of other agents that share this browser.",
    ),
    "page_text": tool(
        page_text,
        "Read the visible text of a page or of one element.",
        {"selector": TEXT, "limit": {"type": "integer", "description": "Maximum characters. Default 20000."}, **TAB},
    ),
    "snapshot": tool(snapshot, "List the interactive elements of a page with refs for click and type_text.", TAB),
    "click": tool(click, "Click an element by ref or selector.", {**TARGET, **TAB}),
    "type_text": tool(
        type_text,
        "Type text into an element, or into the focused element. Newlines press Enter.",
        {**TARGET, "text": TEXT, "clear": {"type": "boolean"}, "submit": {"type": "boolean"}, **TAB},
        ["text"],
    ),
    "upload_file": tool(
        upload_file,
        "Put local files into a file input: the page's first one when no ref or selector is given.",
        {**TARGET, "paths": {"type": "array", "items": TEXT, "description": "Absolute paths."}, **TAB},
        ["paths"],
    ),
    "press_key": tool(
        press_key,
        "Press a key in the focused element of a page, for example Enter, Escape, ArrowDown or a.",
        {
            "key": TEXT,
            "modifiers": {"type": "array", "items": {"type": "string", "enum": list(MODIFIERS)}},
            "repeat": {"type": "integer"},
            **TAB,
        },
        ["key"],
    ),
    "eval_page": tool(
        eval_page,
        "Run JavaScript in the page as the body of an async function. Use return to send back a JSON value.",
        {"code": TEXT, **TAB},
        ["code"],
    ),
    "scroll": tool(scroll, "Scroll down, or up if negative.", {"pixels": {"type": "integer"}, **TAB}, ["pixels"]),
    "screenshot": tool(screenshot, "A picture of the page as it is painted now. Prefer snapshot or page_text.", TAB),
}


def call_tool(name, arguments):
    if name not in TOOLS:
        return {"content": [{"type": "text", "text": f"Unknown tool {name}"}], "isError": True}
    try:
        BROWSER.replace_if_idle()
        result = TOOLS[name]["handler"](arguments or {})
    except ToolError as error:
        return {"content": [{"type": "text", "text": str(error)}], "isError": True}
    except KeyError as error:
        return {"content": [{"type": "text", "text": f"Missing argument {error}"}], "isError": True}
    finally:
        BROWSER.last_used = time.monotonic()
    return {"content": [result if isinstance(result, dict) else {"type": "text", "text": str(result)}]}


def answer(message):
    method = message.get("method")
    if method == "initialize":
        return {
            "protocolVersion": message["params"].get("protocolVersion", PROTOCOL_VERSION),
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "ladybird", "version": "1"},
            "instructions": __doc__.split("\n\n")[1].replace("\n", " "),
        }
    if method == "tools/list":
        listed = [{"name": name, **{k: v for k, v in entry.items() if k != "handler"}} for name, entry in TOOLS.items()]
        return {"tools": listed}
    if method == "tools/call":
        return call_tool(message["params"]["name"], message["params"].get("arguments"))
    if method == "ping":
        return {}
    return None


def main():
    atexit.register(BROWSER.stop)
    for line in sys.stdin.buffer:
        if not line.strip():
            continue
        message = json.loads(line)
        if "id" not in message:
            continue
        result = answer(message)
        reply = {"jsonrpc": "2.0", "id": message["id"]}
        if result is None:
            reply["error"] = {"code": -32601, "message": f"Method not found: {message.get('method')}"}
        else:
            reply["result"] = result
        sys.stdout.buffer.write(json.dumps(reply).encode() + b"\n")
        sys.stdout.buffer.flush()


if __name__ == "__main__":
    main()
