#!/usr/bin/env python3
"""Drives a local page through the MCP server, with a throwaway profile. Run it with the folder of the browser:

    py Fork\\ladybird-mcp\\test_server.py Build\\release\\bin
"""

import contextlib
import http.server
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

import server

PAGE = b"""<!doctype html><title>Test page</title>
<input id="who" placeholder="Name"><button onclick="out.textContent = 'Hello, ' + who.value">Greet</button>
<input id="file" type="file" onchange="out.textContent = 'file: ' + files[0].name">
<a href="/second">Second page</a><p id="out">nothing yet</p>
<script>addEventListener('keydown', event => { if (event.key === 'Escape') out.textContent = 'escaped'; });</script>"""
ANSWER_TIMEOUT_IN_SECONDS = 240
EXIT_TIMEOUT_IN_SECONDS = 10


class Pages(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"<title>Second</title><p>second page</p>" if self.path == "/second" else PAGE
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *arguments):
        pass


class Client:
    def __init__(self, process):
        self.process = process
        self.next_id = 0

    def request(self, method, params=None):
        self.next_id += 1
        message = {"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params or {}}
        self.process.stdin.write(json.dumps(message).encode() + b"\n")
        self.process.stdin.flush()
        reply = json.loads(self.process.stdout.readline())
        assert reply["id"] == self.next_id and "result" in reply, reply
        return reply["result"]

    def close(self):
        self.process.stdin.close()
        self.process.wait(timeout=30)

    def tool(self, name, **arguments):
        result = self.request("tools/call", {"name": name, "arguments": arguments})
        assert not result.get("isError"), (name, result)
        return result["content"][0]

    def text(self, name, **arguments):
        return self.tool(name, **arguments)["text"]


def run(client, site, upload):
    assert client.request("initialize", {"protocolVersion": "2024-11-05"})["serverInfo"]["name"] == "ladybird"
    names = {tool["name"] for tool in client.request("tools/list")["tools"]}
    assert {"open_tab", "snapshot", "click", "eval_page"} <= names, names

    assert "Test page" in client.text("open_tab", url=site)
    elements = client.text("snapshot")
    field = next(line.split()[0] for line in elements.splitlines() if '"Name"' in line)
    button = next(line.split()[0] for line in elements.splitlines() if '"Greet"' in line)
    assert field.startswith("e") and button.startswith("e"), elements
    client.text("type_text", ref=field, text="Ladybird")
    client.text("click", ref=button)
    assert "Hello, Ladybird" in client.text("page_text")
    assert client.text("page_text", selector="#out") == "Hello, Ladybird"

    client.text("click", selector="#who")
    client.text("type_text", text="!")
    client.text("press_key", key="a", modifiers=["shift"], repeat=2)
    assert client.text("eval_page", code="return who.value") == "Ladybird!AA"
    client.text("press_key", key="Escape")
    assert client.text("eval_page", code="return document.querySelector('#out').textContent") == "escaped"
    client.text("upload_file", paths=[str(upload)])
    assert client.text("eval_page", code="return out.textContent") == f"file: {upload.name}"
    waited = "await new Promise(done => setTimeout(done, 50)); return [1, {a: 2}]"
    assert client.text("eval_page", code=waited) == '[1, {"a": 2}]'

    assert "Second" in client.text("open_tab", url=site + "second")
    tabs = client.text("list_tabs")
    assert "Test page" in tabs and "(active): Second" in tabs, tabs
    # The browser starts with a tab of its own, so there are three.
    first, second = (int(line.split()[0].rstrip(":")) for line in tabs.splitlines() if "127.0.0.1" in line)
    assert "Test page" in client.text("navigate", url=site, id=second)
    assert "Second" in client.text("navigate", action="back")
    assert client.text("eval_page", code="return document.title", tab=first) == "Test page"
    assert client.tool("screenshot")["mimeType"] == "image/png"
    assert str(second) not in client.text("close_tabs", ids=[second])

    missing = client.request("tools/call", {"name": "click", "arguments": {"selector": "#not-there"}})
    assert missing["isError"] and "no such element" in missing["content"][0]["text"], missing
    unnamed = client.request("tools/call", {"name": "click", "arguments": {}})
    assert unnamed["isError"] and "Give a ref" in unnamed["content"][0]["text"], unnamed


def run_shared_sign_in(start, site):
    """A browser that was open before the user signed in elsewhere sees the sign-in once it has been idle."""
    with start(LADYBIRD_MCP_IDLE_SECONDS="1") as stale, start() as other:
        stale.text("open_tab", url=site)
        assert stale.text("eval_page", code="return document.cookie") == ""
        old_tab = int(stale.text("list_tabs").splitlines()[-1].split()[0].rstrip(":"))
        other.text("open_tab", url=site)
        other.text("eval_page", code="document.cookie = 'signed=in; max-age=86400'")
        other.close()
        time.sleep(1.5)
        opened = stale.text("open_tab", url=site)
        assert stale.text("eval_page", code="return document.cookie") == "signed=in", "the sign-in was not seen"
        assert f"tab {old_tab}:" not in opened, "a tab number was used again after the restart"


def run_refresh_sign_ins(start, site):
    """A browser in constant use sees a sign-in made elsewhere when asked to, and keeps its pages."""
    with start() as stale, start() as other:
        stale.text("open_tab", url=site)
        stale.text("open_tab", url=site + "second")
        other.text("open_tab", url=site)
        other.text("eval_page", code="document.cookie = 'renewed=yes; max-age=86400'")
        other.close()
        assert "renewed" not in stale.text("eval_page", code="return document.cookie")
        tabs = stale.text("refresh_sign_ins")
        assert "Test page" in tabs and "(active): Second" in tabs, tabs
        assert "renewed=yes" in stale.text("eval_page", code="return document.cookie"), "the sign-in was not seen"


def browser_processes():
    """The processes that run from the folder of the browser, by their ids."""
    command = "Get-CimInstance Win32_Process | % { '{0}|{1}' -f $_.ProcessId, $_.ExecutablePath }"
    listing = subprocess.run(
        ["powershell", "-NoProfile", "-Command", command], capture_output=True, text=True, check=True
    ).stdout
    folder = os.path.normcase(pathlib.Path(sys.argv[1]).resolve())
    processes = (line.partition("|") for line in listing.splitlines())
    return {pid: path for pid, _, path in processes if os.path.normcase(path).startswith(folder + os.sep)}


def check_nothing_left(before):
    """A browser that stays open keeps its files locked, and the next build cannot write them."""
    deadline = time.monotonic() + EXIT_TIMEOUT_IN_SECONDS
    while left := {pid: path for pid, path in browser_processes().items() if pid not in before}:
        assert time.monotonic() < deadline, f"these processes are left: {left}"
        time.sleep(0.5)


def run_browser_death():
    """A browser that has ended is replaced, instead of taking the server down."""
    browser = server.Browser()
    browser.start()
    try:
        browser.driver.kill()
        browser.driver.wait()
        assert browser.request("GET", "/window/handles")
    finally:
        browser.stop()


def main():
    pages = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Pages)
    threading.Thread(target=pages.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        upload = pathlib.Path(directory) / "upload.txt"
        upload.write_text("x")
        environment = {
            **os.environ,
            "LADYBIRD_MCP_BIN": str(pathlib.Path(sys.argv[1]).resolve()),
            "LADYBIRD_MCP_PROFILE_PATH": str(pathlib.Path(directory) / "profile"),
        }
        site = f"http://127.0.0.1:{pages.server_port}/"

        @contextlib.contextmanager
        def start(**extra):
            command = [sys.executable, str(pathlib.Path(__file__).with_name("server.py"))]
            process = subprocess.Popen(
                command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env={**environment, **extra}
            )
            watchdog = threading.Timer(ANSWER_TIMEOUT_IN_SECONDS, process.kill)
            watchdog.start()
            client = Client(process)
            try:
                yield client
            finally:
                watchdog.cancel()
                client.close()

        before = browser_processes()
        with start() as client:
            run(client, site, upload)
        run_shared_sign_in(start, site)
        run_refresh_sign_ins(start, site)
        os.environ.update(environment)
        run_browser_death()
        check_nothing_left(before)
    print("ladybird-mcp test passed")


if __name__ == "__main__":
    main()
