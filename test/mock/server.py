#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR LGPL-2.1-or-later OR GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 7x (se7enx.com)
"""A small mock of the Exponential content REST API (/api/content/v1) for the tests.

It answers like a real site: pages with items/total/limit/offset/nextCursor/links, problem details (RFC 9457)
for errors, the schema (/classes) for signed-in requests only. Standard library only.

    python3 test/mock/server.py --port 8765

The token expk_test signs in. GET /api/content/v1/resolve?path=__last answers a content item whose name is the
request the mock saw before it (path and query), so a test can check what a query sent.
"""
import argparse
import base64
import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

PREFIX = "/api/content/v1"
TOKEN = "expk_test"

CLASSES = {
    "folder": {"name": "Folder", "container": True, "fields": [
        ("name", "Name", "ezstring"),
        ("short_description", "Short description", "ezrichtext"),
    ]},
    "article": {"name": "Article", "container": False, "fields": [
        ("title", "Title", "ezstring"),
        ("intro", "Intro", "ezrichtext"),
        ("rating", "Rating", "ezinteger"),
        ("price", "Price", "ezfloat"),
        ("featured", "Featured", "ezboolean"),
        ("publish_date", "Publish date", "ezdatetime"),
    ]},
}

# location id -> node
NODES = [
    # loc, content, parent, class, names by language, modified, priority, fields
    (2, 1, 1, "folder", {"eng-GB": "Home"}, "2025-01-01T00:00:00+00:00", 0,
     {"name": "Home", "short_description": {"html": "<p>The start.</p>"}}),
    (60, 10, 2, "folder", {"eng-GB": "News"}, "2026-01-10T08:00:00+01:00", 10,
     {"name": "News", "short_description": None}),
    (61, 11, 2, "article", {"eng-GB": "Hello", "ger-DE": "Hallo"}, "2026-03-01T12:30:00-07:00", 20,
     {"title": "Hello", "intro": {"html": "<p>The first story.</p>"}, "rating": 5, "price": 9.5,
      "featured": True, "publish_date": "2026-02-28T09:00:00+00:00"}),
    (62, 12, 2, "article", {"eng-GB": "Older story"}, "2025-05-01T10:00:00+00:00", 30,
     {"title": "Older story", "intro": {"html": "<p>From last year.</p>"}, "rating": 3, "price": 1.25,
      "featured": False, "publish_date": "2025-04-30T00:00:00+00:00"}),
    (63, 13, 60, "article", {"eng-GB": "Inside news"}, "2026-02-01T00:00:00+00:00", 0,
     {"title": "Inside news", "intro": {"html": "<p>Deeper.</p>"}, "rating": None, "price": None,
      "featured": None, "publish_date": None}),
]
ALIASES = {"": 2, "news": 60, "hello": 61, "older-story": 62, "news/inside-news": 63}


class Site:
    def __init__(self):
        self.lock = threading.Lock()
        self.last = ""
        self.by_loc = {n[0]: n for n in NODES}
        self.by_content = {n[1]: n for n in NODES}

    def alias_of(self, loc):
        for alias, l in ALIASES.items():
            if l == loc:
                return alias
        return None

    def path_of(self, loc):
        parts = []
        node = self.by_loc.get(loc)
        while node:
            parts.insert(0, str(node[0]))
            node = self.by_loc.get(node[2])
        return "/1/" + "/".join(parts) + "/"

    def depth_of(self, loc):
        return self.path_of(loc).count("/") - 2

    def content(self, base, node, lang):
        loc, cid, parent, cls, names, modified, priority, fields = node
        language = lang if lang in names else "eng-GB"
        alias = self.alias_of(loc)
        return {
            "id": cid, "remoteId": "mock-o-%d" % cid, "classIdentifier": cls, "className": CLASSES[cls]["name"],
            "name": names[language], "language": language, "languages": sorted(names), "mainLanguage": "eng-GB",
            "published": "2024-12-24T18:00:00+00:00", "modified": modified, "ownerId": 14, "sectionId": 1,
            "mainLocationId": loc, "url": base + "/" + (alias or ""),
            "location": {"id": loc, "remoteId": "mock-n-%d" % loc, "parentId": parent, "contentId": cid,
                         "depth": self.depth_of(loc), "pathString": self.path_of(loc), "priority": priority,
                         "hidden": False, "invisible": False, "urlAlias": alias,
                         "href": base + PREFIX + "/locations/%d" % loc,
                         "childrenHref": base + PREFIX + "/locations/%d/children" % loc},
            "href": base + PREFIX + "/content/%d" % cid,
            "fields": fields,
        }

    def descendants(self, loc, depth):
        result = []
        for node in NODES:
            if node[2] == loc:
                result.append(node)
                if depth > 1:
                    result.extend(self.descendants(node[0], depth - 1))
        return result

    def klass(self, base, identifier):
        c = CLASSES[identifier]
        return {"identifier": identifier, "name": c["name"], "description": None, "schema": c["name"],
                "graphqlType": c["name"], "container": c["container"],
                "fields": [{"identifier": f[0], "name": f[1], "description": None, "datatype": f[2],
                            "required": f[0] in ("title", "name"), "translatable": True, "searchable": True}
                           for f in c["fields"]],
                "itemsHref": base + PREFIX + "/search?class=" + identifier}


SITE = Site()


def problem(status, code, title, detail):
    return status, {"type": "urn:exponential:problem:" + code, "title": title, "status": status,
                    "detail": detail, "code": code}


def page(base, path, query, nodes, lang):
    limit = int(query.get("limit", ["25"])[0])
    if limit < 1:
        return problem(400, "bad_request", "Bad Request", "limit must be at least 1")
    limit = min(limit, 100)
    offset = int(query.get("offset", ["0"])[0])
    if "cursor" in query:
        offset = int(base64.b64decode(query["cursor"][0]).decode().split(":")[1])
    total = len(nodes)
    chunk = nodes[offset:offset + limit]
    more = offset + limit < total
    cursor = base64.b64encode(("exp:%d" % (offset + limit)).encode()).decode() if more else None
    selfq = "%s%s?limit=%d&offset=%d" % (base, path, limit, offset)
    return 200, {"items": [SITE.content(base, n, lang) for n in chunk], "total": total, "limit": limit,
                 "offset": offset, "nextCursor": cursor,
                 "links": {"self": selfq,
                           "next": "%s%s?limit=%d&offset=%d" % (base, path, limit, offset + limit) if more else None,
                           "prev": None}}


SORT_KEYS = {"MODIFIED": lambda n: n[5], "PRIORITY": lambda n: n[6], "NAME": lambda n: n[4]["eng-GB"],
             "NODE_ID": lambda n: n[0], "PATH": lambda n: SITE.path_of(n[0])}


def answer(base, path, query, signed_in):
    lang = query.get("lang", [None])[0]
    if path == "/version":
        return 200, {"api": 1, "apiVersions": [1], "kernel": "mock", "siteaccess": "site", "classes": len(CLASSES)}
    if path == "/classes" or path.startswith("/classes/"):
        if not signed_in:
            return problem(403, "forbidden", "Forbidden",
                           "The schema is readable for signed-in requests only.")
        if path == "/classes":
            return 200, {"items": [SITE.klass(base, c) for c in CLASSES], "schemaHash": "mock"}
        ident = path[len("/classes/"):]
        if ident not in CLASSES:
            return problem(404, "not_found", "Not Found", "No class " + ident)
        return 200, SITE.klass(base, ident)
    if path.startswith("/content/"):
        node = SITE.by_content.get(int(path.split("/")[2])) if path.split("/")[2].isdigit() else None
        if not node:
            return problem(404, "not_found", "Not Found", "No such content")
        return 200, SITE.content(base, node, lang)
    if path.startswith("/locations/"):
        parts = path.split("/")
        loc = int(parts[2]) if parts[2].isdigit() else -1
        if loc not in SITE.by_loc:
            return problem(404, "not_found", "Not Found", "No such location")
        if len(parts) == 3:
            return 200, SITE.content(base, SITE.by_loc[loc], lang)
        depth = int(query.get("depth", ["1"])[0])
        nodes = SITE.descendants(loc, depth)
        if "class" in query:
            wanted = query["class"][0].split(",")
            nodes = [n for n in nodes if n[3] in wanted]
        sort = query.get("sort", ["PRIORITY"])[0]
        nodes.sort(key=SORT_KEYS.get(sort, SORT_KEYS["PRIORITY"]),
                   reverse=query.get("order", ["ASC"])[0] == "DESC")
        return page(base, PREFIX + path, query, nodes, lang)
    if path == "/search":
        if "q" not in query:
            return problem(400, "bad_request", "Bad Request", "q is required")
        words = query["q"][0].lower()
        nodes = [n for n in NODES if words in json.dumps(n[7]).lower() or words in n[4]["eng-GB"].lower()]
        if "class" in query:
            wanted = query["class"][0].split(",")
            nodes = [n for n in nodes if n[3] in wanted]
        if "parentLocationId" in query:
            parent = query["parentLocationId"][0]
            nodes = [n for n in nodes if "/%s/" % parent in SITE.path_of(n[0]) and str(n[0]) != parent]
        return page(base, PREFIX + path, query, nodes, lang)
    if path == "/resolve":
        alias = query.get("path", ["/"])[0].strip("/")
        if alias == "__last":
            node = SITE.by_loc[2]
            item = SITE.content(base, node, None)
            item["name"] = SITE.last
            return 200, item
        if alias not in ALIASES:
            return problem(404, "not_found", "Not Found", "No such URL alias")
        return 200, SITE.content(base, SITE.by_loc[ALIASES[alias]], lang)
    return problem(404, "not_found", "Not Found", "No such route")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        url = urlparse(self.path)
        base = "http://%s" % self.headers.get("Host", "127.0.0.1")
        if not url.path.startswith(PREFIX):
            status, body = problem(404, "not_found", "Not Found", "Not an API route")
        else:
            path = url.path[len(PREFIX):] or "/"
            query = parse_qs(url.query)
            signed_in = self.headers.get("Authorization", "") == "Bearer " + TOKEN
            if self.headers.get("Authorization") and not signed_in:
                status, body = problem(401, "unauthorized", "Unauthorized", "The token is not valid.")
            else:
                with SITE.lock:
                    status, body = answer(base, path, query, signed_in)
                    if query.get("path", [""])[0].strip("/") != "__last":
                        SITE.last = url.path[len(PREFIX):] + ("?" + url.query if url.query else "")
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json" if status < 400 else "application/problem+json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, fmt, *args):
        pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    ThreadingHTTPServer((args.host, args.port), Handler).serve_forever()


if __name__ == "__main__":
    main()
