#!/usr/bin/env python3
"""Copies what a Zen (or Firefox) profile holds into a Ladybird profile: bookmarks, the search settings, the cookies
that keep the user signed in, and extensions.

    py Fork\\import-from-zen.py                 shows what it would do
    py Fork\\import-from-zen.py --apply         does it; close Ladybird first
    py Fork\\import-from-zen.py --self-test     checks the conversions

It never writes to the Zen profile. It keeps a copy of each Ladybird file that it changes, next to the file.
Saved passwords are not copied: Ladybird has no place for them.
"""

import argparse
import configparser
import json
import os
import pathlib
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.parse
import uuid

BOOKMARK, FOLDER = 1, 2
# The folders of a Firefox profile that hold what the user made. The toolbar is what Ladybird shows as its bar.
ROOTS = {"toolbar_____": None, "menu________": "Bookmarks Menu", "unfiled_____": "Other Bookmarks"}
SCHEMES = ("http://", "https://", "file://", "about:", "view-source:")
NAMESPACE = uuid.UUID("6f0f4e0e-5a1b-4c58-9d5e-2f1a7d0c9b11")
BACKUP_SUFFIX = ".before-import"
# How Firefox numbers the SameSite attribute, and how Ladybird does (HTTP::Cookie::SameSite).
SAME_SITE = {0: 1, 1: 3, 2: 2}
SAME_SITE_NOT_SET = 0
# Of a cookie that both browsers have, the one that was used last is kept.
INSERT_COOKIE = (
    "INSERT INTO Cookies (name, value, same_site, creation_time, last_access_time, expiry_time, domain, path,"
    " secure, http_only, host_only, persistent, partition_key) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1, ?)"
    " ON CONFLICT(name, domain, host_only, path, partition_key) DO UPDATE SET value = excluded.value,"
    " same_site = excluded.same_site, last_access_time = excluded.last_access_time,"
    " expiry_time = excluded.expiry_time, secure = excluded.secure, http_only = excluded.http_only"
    " WHERE excluded.last_access_time > Cookies.last_access_time"
)
INSTALL_TIMEOUT_IN_SECONDS = 300
SECONDS_BETWEEN_LOOKS = 2
SECONDS_FOR_THE_LAST_INSTALL_TO_SETTLE = 10
SW_SHOWMINNOACTIVE = 7
BUILT_BROWSER = pathlib.Path(__file__).parent.parent / "Build" / "release" / "bin" / "ladybird.exe"


def zen_profile():
    root = pathlib.Path(os.environ["APPDATA"]) / "zen"
    listing = configparser.ConfigParser()
    listing.read(root / "profiles.ini", encoding="utf-8")
    for section in listing.sections():
        path = listing[section].get("Path")
        if not path:
            continue
        profile = root / path if listing[section].get("IsRelative") == "1" else pathlib.Path(path)
        if (profile / "places.sqlite").exists():
            return profile
    sys.exit("No Zen profile with bookmarks was found. Give one with --zen-profile.")


def read_bookmark_rows(places):
    """The rows of the bookmark table, read from a copy so that a running Zen is not disturbed."""
    with tempfile.TemporaryDirectory() as directory:
        for suffix in ("", "-wal", "-shm"):
            if os.path.exists(str(places) + suffix):
                shutil.copy2(str(places) + suffix, os.path.join(directory, "places.sqlite" + suffix))
        connection = sqlite3.connect(os.path.join(directory, "places.sqlite"))
        try:
            return connection.execute(
                "SELECT b.id, b.parent, b.type, b.position, b.title, b.guid, b.dateAdded, b.lastModified, p.url"
                " FROM moz_bookmarks b LEFT JOIN moz_places p ON p.id = b.fk ORDER BY b.parent, b.position"
            ).fetchall()
        finally:
            connection.close()


def item_of(row, children_of):
    identifier, _, kind, _, title, guid, added, modified, url = row
    item = {
        "id": str(uuid.uuid5(NAMESPACE, guid)),
        "dateAdded": (added or 0) // 1000,
        "lastModified": (modified or added or 0) // 1000,
    }
    if kind == BOOKMARK and url and url.startswith(SCHEMES):
        return {**item, "type": "bookmark", "url": url, **({"title": title} if title else {})}
    if kind == FOLDER:
        children = [item_of(child, children_of) for child in children_of.get(identifier, [])]
        return {**item, "type": "folder", "title": title or "", "children": [child for child in children if child]}
    return None


def ladybird_items(rows):
    """The bookmarks as Ladybird stores them: those of the toolbar first, the others in a folder of their own."""
    children_of = {}
    for row in rows:
        children_of.setdefault(row[1], []).append(row)
    items = []
    for row in rows:
        if row[5] not in ROOTS:
            continue
        children = item_of(row, children_of)["children"]
        if ROOTS[row[5]] is None:
            items = children + items
        elif children:
            items.append({**item_of(row, children_of), "title": ROOTS[row[5]]})
    return items


def with_imported_bookmarks(store, items):
    known = {item["id"] for item in store.get("items", [])}
    new_items = [item for item in items if item["id"] not in known]
    return {**store, "version": store.get("version", 2), "items": store.get("items", []) + new_items}


def read_cookie_rows(cookies):
    with tempfile.TemporaryDirectory() as directory:
        for suffix in ("", "-wal", "-shm"):
            if os.path.exists(str(cookies) + suffix):
                shutil.copy2(str(cookies) + suffix, os.path.join(directory, "cookies.sqlite" + suffix))
        connection = sqlite3.connect(os.path.join(directory, "cookies.sqlite"))
        try:
            return connection.execute(
                "SELECT name, value, sameSite, creationTime, lastAccessed, expiry, host, path, isSecure, isHttpOnly,"
                " originAttributes FROM moz_cookies"
            ).fetchall()
        finally:
            connection.close()


def partition_key_of(origin_attributes):
    """Firefox writes the site that a cookie is kept apart for as ^partitionKey=(https,example.com)."""
    attributes = urllib.parse.parse_qs(origin_attributes.lstrip("^"))
    if set(attributes) - {"partitionKey"}:
        return None
    if "partitionKey" not in attributes:
        return ""
    parts = attributes["partitionKey"][0].strip("()").split(",")
    return f"{parts[0]}://{parts[1]}" if len(parts) >= 2 else None


def ladybird_cookies(rows, now_in_milliseconds):
    """The cookies as rows of Ladybird's table. Those of a container or a private window, and expired ones, are left."""
    cookies = []
    for name, value, same_site, created, accessed, expiry, host, path, secure, http_only, origin_attributes in rows:
        partition_key = partition_key_of(origin_attributes or "")
        if partition_key is None or expiry <= now_in_milliseconds:
            continue
        cookies.append((
            name, value, SAME_SITE.get(same_site, SAME_SITE_NOT_SET), created // 1000, accessed // 1000, expiry,
            host.lstrip("."), path, int(bool(secure)), int(bool(http_only)), int(not host.startswith(".")),
            partition_key,
        ))  # fmt: skip
    return cookies


def write_cookies(database, cookies):
    """Adds the cookies, and returns how many rows changed. A copy of the database is kept the first time."""
    backup = database.with_name(database.name + BACKUP_SUFFIX)
    connection = sqlite3.connect(database)
    try:
        if not backup.exists():
            copy = sqlite3.connect(backup)
            connection.backup(copy)
            copy.close()
        before = connection.total_changes
        with connection:
            connection.executemany(INSERT_COOKIE, cookies)
        return connection.total_changes - before
    finally:
        connection.close()


def zen_preferences(profile):
    text = (profile / "prefs.js").read_text(encoding="utf-8", errors="ignore")
    preferences = {}
    for line in text.splitlines():
        if line.startswith('user_pref("') and line.endswith(");"):
            name, _, value = line[len('user_pref("'):-2].partition('", ')
            preferences[name] = value
    return preferences


def with_imported_settings(settings, preferences):
    """Only what the user did not set in Ladybird yet is taken from Zen."""
    if "searchEngine" in settings:
        return settings
    engine = json.loads(preferences.get("browser.urlbar.placeholderName", "null"))
    if not engine:
        return settings
    suggestions = preferences.get("browser.search.suggest.enabled", "true") == "true"
    return {**settings, "searchEngine": {"engine": engine, "suggestions": suggestions}}


def read_json(path, default):
    return json.loads(path.read_text(encoding="utf-8")) if path.exists() else default


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    backup = path.with_name(path.name + BACKUP_SUFFIX)
    if path.exists() and not backup.exists():
        shutil.copy2(path, backup)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    os.replace(temporary, path)


def count(items):
    return sum(1 + count(item.get("children", [])) for item in items)


def installed_extension_ids(profile_name):
    data = pathlib.Path(os.environ["LOCALAPPDATA"]) / "Ladybird" / "Profiles" / profile_name
    listing = read_json(data / "Extensions" / "InstalledExtensions.json", {})
    return {entry["id"] for entry in listing.get("extensionsV2", []) if not entry.get("removed")}


def install_extensions(browser, profile_name, packages):
    """The browser installs the packages itself, and only those whose signature it accepts.

    Only a browser with a window owns its profile and may install, so one starts minimized and is closed afterwards.
    """
    before = installed_extension_ids(profile_name)
    command = [str(browser), "--profile", profile_name]
    for package in packages:
        command += ["--install-extension", str(package)]
    minimized = subprocess.STARTUPINFO(dwFlags=subprocess.STARTF_USESHOWWINDOW, wShowWindow=SW_SHOWMINNOACTIVE)
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen([*command, "about:blank"], stderr=log, startupinfo=minimized)
        deadline = time.monotonic() + INSTALL_TIMEOUT_IN_SECONDS
        while time.monotonic() < deadline and process.poll() is None:
            time.sleep(SECONDS_BETWEEN_LOOKS)
            if len(installed_extension_ids(profile_name) - before) >= len(packages):
                break
        time.sleep(SECONDS_FOR_THE_LAST_INSTALL_TO_SETTLE)
        # shortcut: the browser is stopped, not asked to close, because a close request from a script went unanswered
        # on Windows. Ask first once that works.
        subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"], capture_output=True)
        log.seek(0)
        messages = log.read().decode("utf-8", "replace").splitlines()
    return installed_extension_ids(profile_name) - before, [line for line in messages if "Unable to install" in line]


def self_test():
    rows = [
        (1, 0, FOLDER, 0, "", "root________", 0, 0, None),
        (2, 1, FOLDER, 0, "toolbar", "toolbar_____", 0, 0, None),
        (3, 1, FOLDER, 1, "menu", "menu________", 0, 0, None),
        (4, 2, FOLDER, 0, "Work", "guid-folder", 5000, 6000, None),
        (5, 4, BOOKMARK, 0, "Site", "guid-site", 7000, 0, "https://example.com/"),
        (6, 4, BOOKMARK, 1, "Query", "guid-query", 7000, 0, "place:sort=8"),
        (7, 4, 3, 2, None, "guid-separator", 7000, 0, None),
        (8, 3, BOOKMARK, 0, None, "guid-menu", 9000, 9000, "http://example.org/"),
    ]
    items = ladybird_items(rows)
    assert [item["title"] for item in items] == ["Work", "Bookmarks Menu"], items
    work = items[0]
    assert work["type"] == "folder" and work["dateAdded"] == 5 and work["lastModified"] == 6, work
    assert [child["url"] for child in work["children"]] == ["https://example.com/"], work
    assert work["children"][0]["lastModified"] == 7 and "title" not in items[1]["children"][0], items
    assert count(items) == 4

    store = {"version": 2, "items": [{"id": "kept", "type": "bookmark", "url": "https://ladybird.org/"}]}
    once = with_imported_bookmarks(store, items)
    assert [item["id"] for item in once["items"]][0] == "kept" and len(once["items"]) == 3
    assert with_imported_bookmarks(once, items) == once and len(store["items"]) == 1

    partitioned = "^partitionKey=%28https%2Ctop.example%29"
    rows = [
        ("a", "1", 0, 5_000_000, 6_000_000, 9_000, ".example.com", "/", 1, 1, ""),
        ("b", "2", 256, 5_000_000, 6_000_000, 9_000, "www.example.com", "/x", 0, 0, partitioned),
        ("expired", "3", 1, 5_000_000, 6_000_000, 100, "example.com", "/", 0, 0, ""),
        ("container", "4", 1, 5_000_000, 6_000_000, 9_000, "example.com", "/", 0, 0, "^userContextId=2"),
    ]
    cookies = ladybird_cookies(rows, 1_000)
    assert cookies == [
        ("a", "1", 1, 5_000, 6_000, 9_000, "example.com", "/", 1, 1, 0, ""),
        ("b", "2", 0, 5_000, 6_000, 9_000, "www.example.com", "/x", 0, 0, 1, "https://top.example"),
    ], cookies
    with tempfile.TemporaryDirectory() as directory:
        database = pathlib.Path(directory) / "Ladybird.db"
        connection = sqlite3.connect(database)
        connection.execute(
            "CREATE TABLE Cookies (name, value, same_site, creation_time, last_access_time, expiry_time, domain,"
            " path, secure, http_only, host_only, persistent, partition_key,"
            " PRIMARY KEY(name, domain, host_only, path, partition_key))"
        )
        connection.execute(
            "INSERT INTO Cookies (name, value, last_access_time, domain, host_only, path, partition_key)"
            " VALUES ('a', 'used later in Ladybird', 7000, 'example.com', 0, '/', '')"
        )
        connection.commit()
        connection.close()
        assert write_cookies(database, cookies) == 1
        used_since = [cookie[:4] + (8_000,) + cookie[5:] for cookie in cookies]
        assert write_cookies(database, used_since) == 2
        connection = sqlite3.connect(database)
        stored = connection.execute("SELECT name, value, last_access_time FROM Cookies ORDER BY name").fetchall()
        connection.close()
        assert stored == [("a", "1", 8000), ("b", "2", 8000)], stored
        assert (pathlib.Path(directory) / "Ladybird.db.before-import").exists()

    zen = {"browser.urlbar.placeholderName": '"Google"', "browser.search.suggest.enabled": "true"}
    assert with_imported_settings({}, zen) == {"searchEngine": {"engine": "Google", "suggestions": True}}
    assert with_imported_settings({"searchEngine": {"engine": "Kagi"}}, zen) == {"searchEngine": {"engine": "Kagi"}}
    assert with_imported_settings({"a": 1}, {}) == {"a": 1}
    print("self-test passed")


def browser_is_running():
    listing = subprocess.run(["tasklist", "/FI", "IMAGENAME eq ladybird.exe", "/NH"], capture_output=True, text=True)
    return "ladybird.exe" in listing.stdout.lower()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--zen-profile", type=pathlib.Path)
    parser.add_argument("--ladybird-profile", default="developer", help="the name of the Ladybird profile")
    parser.add_argument("--browser", type=pathlib.Path, default=BUILT_BROWSER)
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()

    zen = arguments.zen_profile or zen_profile()
    config = pathlib.Path(os.environ["APPDATA"]) / "Ladybird" / "Profiles" / arguments.ladybird_profile
    items = ladybird_items(read_bookmark_rows(zen / "places.sqlite"))
    bookmarks = with_imported_bookmarks(read_json(config / "Bookmarks.json", {}), items)
    settings_before = read_json(config / "Settings.json", {})
    settings = with_imported_settings(settings_before, zen_preferences(zen))
    packages = sorted((zen / "extensions").glob("*.xpi"))
    data = pathlib.Path(os.environ["LOCALAPPDATA"]) / "Ladybird" / "Profiles" / arguments.ladybird_profile
    cookies = ladybird_cookies(read_cookie_rows(zen / "cookies.sqlite"), int(time.time() * 1000))
    print(f"cookies in Zen that are still valid: {len(cookies)}")
    print(f"bookmarks and folders after the import: {count(bookmarks['items'])}")
    print(f"search settings: {settings.get('searchEngine')}")
    print(f"extension packages: {len(packages)}")
    if not arguments.apply:
        return print("Nothing was changed. Run again with --apply.")
    if browser_is_running():
        sys.exit("Ladybird is running. Close it first: it would write its own bookmarks over the imported ones.")

    write_json(config / "Bookmarks.json", bookmarks)
    if settings != settings_before:
        write_json(config / "Settings.json", settings)
    print(f"cookies added: {write_cookies(data / 'Ladybird.db', cookies)}")
    installed_before = installed_extension_ids(arguments.ladybird_profile)
    packages = [package for package in packages if package.stem not in installed_before]
    if not packages:
        return print("every extension is installed already")
    installed, problems = install_extensions(arguments.browser, arguments.ladybird_profile, packages)
    print(f"extensions installed now: {len(installed)} of {len(packages)}")
    for problem in problems:
        print("  " + problem)

if __name__ == "__main__":
    main()
