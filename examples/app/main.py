"""A link shortener on ZestDB: a web page, a JSON API and redirects that count their clicks.

Keys: `link:<code>` holds the URL, `clicks:<code>` its click counter; both expire together when the link has a TTL.
"""
import html
import os
import re
import secrets
import time
import warnings
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
from typing import Any
from urllib.parse import urlparse

import zestdb
from fastapi import FastAPI, Form, HTTPException, Request
from fastapi.responses import HTMLResponse, JSONResponse, RedirectResponse
from pydantic import BaseModel, Field
from zestdb import Match, TransactionConflictError, ZestError

CODE = re.compile(r"[A-Za-z0-9_-]{1,32}")  # codes come from URLs: nothing else may reach a command

# The app talks to ZestDB over the Compose network, without TLS
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)
db: zestdb.Client


@asynccontextmanager
async def lifespan(_: FastAPI) -> AsyncIterator[None]:
    global db
    deadline = time.time() + 60
    while True:  # the server may still be starting
        try:
            db = zestdb.connect(os.environ.get("ZEST_HOST", "127.0.0.1"), port=int(os.environ.get("ZEST_PORT", "7321")),
                                username=os.environ.get("ZEST_USER", "app"), password=os.environ.get("ZEST_PASSWORD", "app-secret"))
            break
        except zestdb.ConnectionError:
            if time.time() > deadline:
                raise
            time.sleep(1)
    yield
    db.close()


app = FastAPI(title="ZestDB link shortener", lifespan=lifespan)


class NewLink(BaseModel):
    url: str
    ttl: int | None = Field(default=None, gt=0, description="seconds before the link expires")


def check_url(url: str) -> str:
    parsed = urlparse(url)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise HTTPException(422, "the URL must start with http:// or https://")
    return url


def check_code(code: str) -> str:
    if not CODE.fullmatch(code):
        raise HTTPException(404, "no such link")
    return code


def create(url: str, ttl: int | None) -> str:
    check_url(url)
    if ttl is not None and ttl <= 0:
        raise HTTPException(422, "the TTL must be a positive number of seconds")
    while True:
        code = secrets.token_urlsafe(4)
        link, clicks = f"link:{code}", f"clicks:{code}"
        try:  # both keys or none: a link never exists without its counter
            db.transaction().check(link, None).set(link, url, ttl=ttl).set(clicks, 0, ttl=ttl).execute()
            return code
        except TransactionConflictError:  # this code is taken
            continue


def describe(code: str) -> dict[str, Any]:
    check_code(code)
    url, clicks, ttl = db.pipeline().get(f"link:{code}", raw=True).get(f"clicks:{code}", 0).ttl(f"link:{code}").execute()
    if url is None:
        raise HTTPException(404, "no such link")
    return {"code": code, "url": url, "clicks": clicks, "ttl": ttl}


def codes(limit: int = 50) -> list[str]:
    return [k.removeprefix("link:") for k in db.keys(Match.PREFIX, "link:", limit=limit)]


@app.post("/api/links", status_code=201)
def api_create(link: NewLink) -> dict[str, Any]:
    return describe(create(link.url, link.ttl))


@app.get("/api/links")
def api_list() -> list[dict[str, Any]]:
    return [describe(code) for code in codes()]


@app.get("/api/links/{code}")
def api_get(code: str) -> dict[str, Any]:
    return describe(code)


@app.delete("/api/links/{code}", status_code=204)
def api_delete(code: str) -> None:
    check_code(code)
    if not db.transaction().delete(f"link:{code}").delete(f"clicks:{code}").execute()[0]:
        raise HTTPException(404, "no such link")


@app.get("/api/stats")
def api_stats() -> dict[str, Any]:
    """The database summary, replication state included."""
    return db.info().raw


@app.get("/", response_class=HTMLResponse)
def home() -> str:
    rows = []
    for code in codes():
        try:
            link = describe(code)
        except HTTPException:  # expired between `keys` and `get`
            continue
        expires = "never" if link["ttl"] < 0 else f"in {link['ttl']} s"
        rows.append(f"<tr><td><a href='/{code}'>/{code}</a></td><td>{html.escape(link['url'])}</td>"
                    f"<td>{link['clicks']}</td><td>{expires}</td></tr>")
    return f"""<!doctype html><html><head><meta charset="utf-8"><title>ZestDB links</title>
<style>body{{font-family:sans-serif;max-width:52rem;margin:2rem auto;padding:0 1rem}}
table{{width:100%;border-collapse:collapse}}td,th{{text-align:left;padding:.4rem;border-bottom:1px solid #ddd}}
input{{padding:.4rem}}</style></head><body>
<h1>Link shortener</h1>
<form method="post" action="/links">
  <input name="url" type="url" placeholder="https://example.com" required size="40">
  <input name="ttl" type="number" min="1" placeholder="TTL (s), optional">
  <button>Shorten</button>
</form>
<table><tr><th>Link</th><th>Target</th><th>Clicks</th><th>Expires</th></tr>{''.join(rows)}</table>
<p><a href="/docs">API</a></p></body></html>"""


@app.post("/links")
def form_create(url: str = Form(...), ttl: str = Form("")) -> RedirectResponse:
    if ttl.strip() and not ttl.strip().isdigit():
        raise HTTPException(422, "the TTL must be a positive number of seconds")
    create(url, int(ttl) if ttl.strip() else None)
    return RedirectResponse("/", status_code=303)


@app.get("/{code}")
def follow(code: str) -> RedirectResponse:
    check_code(code)
    url = db.get(f"link:{code}", raw=True)
    if url is None:
        raise HTTPException(404, "no such link")
    db.incr(f"clicks:{code}")
    return RedirectResponse(str(url), status_code=307)


@app.exception_handler(ZestError)
def zest_error(_: Request, error: Exception) -> JSONResponse:
    return JSONResponse({"detail": f"ZestDB: {error}"}, status_code=502)
