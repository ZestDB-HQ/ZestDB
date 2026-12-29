"""ZestShop: a shop and an admin panel that use nearly every ZestDB command.

- The catalog is read from the replicas (role `read`), the cart, orders and accounts from the primary (role `write`).
- The checkout is a Lua function (`call checkout`), and triggers guard prices and discounts (see shop.lua).
- The admin panel (role `admin`) shows the replicas, runs commands on any node, measures how fast a write reaches the
  replicas, and manages products, orders, archives, settings, users and scripts. Its live feed comes from `observe`.
"""
import asyncio
import dataclasses
import hashlib
import itertools
import json
import os
import re
import secrets
import threading
import time
from collections.abc import AsyncIterator, Awaitable, Callable
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any, TypedDict
from urllib.parse import urlparse

from fastapi import Depends, FastAPI, Form, HTTPException, Request
from fastapi.responses import HTMLResponse, JSONResponse, RedirectResponse, Response, StreamingResponse
from fastapi.templating import Jinja2Templates
from pydantic import BaseModel, Field
from zestdb import ConnectionError as ZestConnectionError
from zestdb import EventType, FunctionNotFoundError, Match, ScriptingError, TransactionConflictError, ZestError

from zest import Node, trace

PRIMARY = os.environ.get("ZEST_PRIMARY", "127.0.0.1:7321")
REPLICAS = [a for a in os.environ.get("ZEST_REPLICAS", "").split(",") if a]
GRAFANA_URL = os.environ.get("GRAFANA_URL", "http://localhost:3000")
PROMETHEUS_URL = os.environ.get("PROMETHEUS_URL", "http://localhost:9090")

SESSION_TTL = 1800  # seconds, renewed on every page
CART_TTL = 3600
USER = re.compile(r"[a-z0-9_]{3,20}")
PRODUCT = re.compile(r"[a-z0-9-]{1,24}")

shop = Node("primary", PRIMARY, "shop", os.environ.get("ZEST_SHOP_PASSWORD", "shop-secret"))
replica_names = [f"replica{i + 1}" for i in range(len(REPLICAS))]
readers = [Node(name, a, "reader", os.environ.get("ZEST_READER_PASSWORD", "reader-secret")) for name, a in zip(replica_names, REPLICAS)]
admins = {"primary": Node("primary", PRIMARY, "admin", os.environ.get("ZEST_ADMIN_PASSWORD", "admin-secret"))}
admins.update({name: Node(name, a, "admin", os.environ.get("ZEST_ADMIN_PASSWORD", "admin-secret")) for name, a in zip(replica_names, REPLICAS)})
next_reader = itertools.cycle(range(len(readers)))
templates = Jinja2Templates(directory=Path(__file__).parent / "templates")
SCRIPT = (Path(__file__).parent / "shop.lua").read_text()

SEED = [
    ("espresso", "Espresso beans", "1 kg of dark roast", 1890, 40),
    ("grinder", "Hand grinder", "Ceramic burrs, 30 settings", 4900, 12),
    ("kettle", "Gooseneck kettle", "1 L, for pour-over", 3500, 8),
    ("mug", "Enamel mug", "350 ml", 1200, 100),
    ("filters", "Paper filters", "Pack of 100", 650, 250),
]


class SessionUser(TypedDict):
    name: str
    admin: bool
    session_ttl: int


# --- helpers -------------------------------------------------------------------------------------------------------

def suffix(key: str, prefix: str) -> str:
    return key[len(prefix):]


def reader() -> Node:
    """The next replica that answers, or the primary if none does."""
    for _ in range(len(readers)):
        db = readers[next(next_reader)]
        try:
            db.exists("ping")
            return db
        except ZestError:
            continue
    return shop


def hash_password(password: str, salt: str | None = None) -> tuple[str, str]:
    salt = salt or secrets.token_hex(16)
    return salt, hashlib.pbkdf2_hmac("sha256", password.encode(), bytes.fromhex(salt), 100_000).hex()


def redirect(path: str, msg: str = "", err: str = "") -> RedirectResponse:
    query = "&".join(f"{k}={v}" for k, v in (("msg", msg), ("err", err)) if v)
    return RedirectResponse(path + ("?" + query.replace(" ", "+") if query else ""), status_code=303)


def check(pattern: re.Pattern[str], value: str, what: str) -> str:
    if not pattern.fullmatch(value):
        raise HTTPException(422, f"invalid {what}")
    return value


def wait_for_primary() -> None:
    deadline = time.time() + 120
    while True:
        try:
            admins["primary"].info()
            return
        except ZestError:
            if time.time() > deadline:
                raise
            time.sleep(1)


def load_script() -> None:
    admins["primary"].admin.script_load("shop", SCRIPT)


def seed() -> None:
    if shop.count(Match.PREFIX, "product:") != 0:
        return
    batch = shop.pipeline()
    for pid, name, description, price, stock in SEED:
        batch.setnx(f"product:{pid}", {"name": name, "description": description}).set(f"price:{pid}", price).set(f"stock:{pid}", stock)
    batch.set("sale:mug", 20, ttl=6 * 3600).execute()
    salt, digest = hash_password("admin")
    shop.setnx("account:admin", {"salt": salt, "hash": digest, "admin": True})


# The keys of the live feed. Never `.*`: it would send the sessions and the password hashes to the browser
LIVE_KEYS = "(product|price|stock|sale|order|status):.*"
live_pages: set[asyncio.Queue[str]] = set()  # one queue per open live feed


def publish(message: str) -> None:
    for page in live_pages:
        if not page.full():  # a browser that reads too slowly misses events
            page.put_nowait(message)


def follow_changes(loop: asyncio.AbstractEventLoop) -> None:
    """Runs in a thread: one observer on the primary feeds every page."""
    while True:
        try:
            with shop.observe(Match.REGEX, LIVE_KEYS, on=list(EventType)) as stream:
                for event in stream:
                    loop.call_soon_threadsafe(publish, json.dumps(dataclasses.asdict(event)))
        except ZestConnectionError:
            time.sleep(1)  # the primary restarted or was restored


@asynccontextmanager
async def lifespan(_: FastAPI) -> AsyncIterator[None]:
    wait_for_primary()
    load_script()
    seed()
    threading.Thread(target=follow_changes, args=(asyncio.get_running_loop(),), daemon=True).start()
    yield


app = FastAPI(title="ZestShop", lifespan=lifespan)


@app.middleware("http")
async def record_commands(request: Request, call_next: Callable[[Request], Awaitable[Response]]) -> Response:
    trace.set([])
    return await call_next(request)


@app.exception_handler(ZestError)
def zest_error(request: Request, error: ZestError) -> Response:
    if request.url.path.startswith("/admin/api") or request.method == "GET":
        return JSONResponse({"detail": str(error)}, status_code=502)
    return redirect(urlparse(request.headers.get("referer", "/")).path or "/", err=str(error))


# --- accounts and sessions -----------------------------------------------------------------------------------------

def current_user(request: Request) -> SessionUser | None:
    sid = request.cookies.get("sid", "")
    if not re.fullmatch(r"[0-9a-f]{32}", sid):
        return None
    # raise_on_error=False: in readOnly mode the renewal is refused, but the session still counts
    name, _, ttl = (shop.pipeline(raise_on_error=False).get(f"session:{sid}", raw=True)
                    .expire(f"session:{sid}", SESSION_TTL).ttl(f"session:{sid}").execute())
    if not isinstance(name, str):
        return None
    account = shop.get(f"account:{name}")
    if not isinstance(account, dict):
        return None
    return {"name": name, "admin": bool(account.get("admin", False)), "session_ttl": ttl}


def require_user(request: Request) -> SessionUser:
    user = current_user(request)
    if user is None:
        raise HTTPException(303, headers={"Location": "/login?err=Log+in+first"})
    return user


def require_admin(request: Request) -> SessionUser:
    user = require_user(request)
    if not user["admin"]:
        raise HTTPException(403, "admins only")
    return user


def render(request: Request, name: str, user: SessionUser | None, **context: Any) -> HTMLResponse:
    return templates.TemplateResponse(request, name, {
        "user": user, "msg": request.query_params.get("msg"), "err": request.query_params.get("err"),
        "commands": trace.get() or [], "grafana": GRAFANA_URL, "prometheus": PROMETHEUS_URL, **context})


@app.get("/login", response_class=HTMLResponse)
def login_page(request: Request) -> HTMLResponse:
    return render(request, "login.html", current_user(request))


@app.post("/login")
def login(name: str = Form(...), password: str = Form(...)) -> RedirectResponse:
    stored = shop.get(f"account:{check(USER, name, 'user name')}")
    if isinstance(stored, dict):
        if secrets.compare_digest(hash_password(password, stored["salt"])[1], stored["hash"]):
            sid = secrets.token_hex(16)
            shop.set(f"session:{sid}", name, ttl=SESSION_TTL)
            response = redirect("/", msg=f"Welcome {name}")
            response.set_cookie("sid", sid, max_age=SESSION_TTL, httponly=True, samesite="lax")
            return response
    return redirect("/login", err="Wrong user name or password")


@app.post("/register")
def register(name: str = Form(...), password: str = Form(...)) -> RedirectResponse:
    check(USER, name, "user name (3 to 20 of a-z, 0-9, _)")
    salt, digest = hash_password(password)
    if not shop.setnx(f"account:{name}", {"salt": salt, "hash": digest, "admin": False}):
        return redirect("/login", err="This name is taken")
    return login(name, password)


@app.post("/logout")
def logout(request: Request) -> RedirectResponse:
    sid = request.cookies.get("sid", "")
    if re.fullmatch(r"[0-9a-f]{32}", sid):
        shop.delete(f"session:{sid}")
    response = redirect("/", msg="Logged out")
    response.delete_cookie("sid")
    return response


# --- shop ----------------------------------------------------------------------------------------------------------

def catalog() -> tuple[list[dict[str, Any]], str, float]:
    start = time.perf_counter()
    db = reader()
    products, prices, stocks, sales = (db.pipeline().get_by(Match.PREFIX, "product:").get_by(Match.PREFIX, "price:")
                                       .get_by(Match.PREFIX, "stock:").get_by(Match.PREFIX, "sale:").execute())
    ttls = {}
    if sales:
        batch = db.pipeline()
        for key in sales:
            batch.ttl(key)
        ttls = dict(zip(sales, batch.execute()))
    items = []
    for key, value in sorted(products.items()):
        pid = suffix(key, "product:")
        price = int(prices.get(f"price:{pid}", 0))
        sale = int(sales.get(f"sale:{pid}", 0))
        items.append({"id": pid, **value, "price": price, "stock": int(stocks.get(f"stock:{pid}", 0)), "sale": sale,
                      "final": price - price * sale // 100, "sale_ttl": int(ttls.get(f"sale:{pid}", -2))})
    return items, db.name, (time.perf_counter() - start) * 1000


@app.get("/", response_class=HTMLResponse)
def home(request: Request) -> HTMLResponse:
    user = current_user(request)
    items, node, ms = catalog()
    return render(request, "shop.html", user, items=items, node=node, ms=ms)


@app.post("/cart/add")
def cart_add(pid: str = Form(...), user: SessionUser = Depends(require_user)) -> RedirectResponse:
    key = f"cart:{user['name']}:{check(PRODUCT, pid, 'product')}"
    if not shop.exists(f"product:{pid}"):
        return redirect("/", err="No such product")
    shop.incr(key)  # raises on a refusal, readOnly for one
    shop.expire(key, CART_TTL)
    return redirect("/", msg="Added to the cart")


@app.get("/cart", response_class=HTMLResponse)
def cart(request: Request, user: SessionUser = Depends(require_user)) -> HTMLResponse:
    prefix = f"cart:{user['name']}:"
    rows = []
    for key, qty in sorted(shop.get_by(Match.PREFIX, prefix).items()):
        pid = suffix(key, prefix)
        ttl, product = shop.pipeline().ttl(key).get(f"product:{pid}").execute()
        name = product["name"] if isinstance(product, dict) else "(removed)"
        rows.append({"id": pid, "qty": qty, "ttl": ttl, "name": name})
    total = shop.call("cart_total", user["name"])
    return render(request, "cart.html", user, rows=rows, total=total)


@app.post("/cart/change")
def cart_change(pid: str = Form(...), delta: int = Form(...), user: SessionUser = Depends(require_user)) -> RedirectResponse:
    key = f"cart:{user['name']}:{check(PRODUCT, pid, 'product')}"
    left = shop.incr(key, delta) if delta > 0 else shop.decr(key, -delta)
    if left <= 0:
        shop.delete(key)
    return redirect("/cart")


@app.post("/cart/keep")
def cart_keep(user: SessionUser = Depends(require_user)) -> RedirectResponse:
    keys = shop.keys(Match.PREFIX, f"cart:{user['name']}:")
    if keys:
        batch = shop.pipeline()
        for key in keys:
            batch.persist(key)
        batch.execute()
    return redirect("/cart", msg="Your cart no longer expires")


@app.post("/cart/clear")
def cart_clear(user: SessionUser = Depends(require_user)) -> RedirectResponse:
    shop.delete_by(Match.PREFIX, f"cart:{user['name']}:")
    return redirect("/cart", msg="Cart emptied")


@app.post("/checkout")
def checkout(user: SessionUser = Depends(require_user)) -> RedirectResponse:
    try:
        order = shop.call("checkout", user["name"])
    except FunctionNotFoundError:
        return redirect("/cart", err="The shop script is not loaded: an admin can load it from the Scripts tab")
    except ScriptingError as e:  # the script refused: empty cart, missing stock...
        return redirect("/cart", err=e.message or str(e))
    return redirect("/orders", msg=f"Order {order} placed")


@app.get("/orders", response_class=HTMLResponse)
def orders(request: Request, user: SessionUser = Depends(require_user)) -> HTMLResponse:
    name = user["name"]
    found = shop.get_by(Match.PREFIX, f"order:{name}:")
    statuses = shop.get_by(Match.PREFIX, f"status:{name}:")
    rows = [{**v, "status": statuses.get("status:" + suffix(k, "order:"), "?")} for k, v in sorted(found.items(), reverse=True) if isinstance(v, dict)]
    return render(request, "orders.html", user, rows=rows, count=shop.count(Match.PREFIX, f"order:{name}:"))


# --- admin: pages and forms ----------------------------------------------------------------------------------------

@app.get("/admin", response_class=HTMLResponse)
def admin_page(request: Request, user: SessionUser = Depends(require_admin)) -> HTMLResponse:
    db = admins["primary"]
    items, _, _ = catalog()
    found, statuses, audit = (db.pipeline().get_by(Match.PREFIX, "order:").get_by(Match.PREFIX, "status:")
                              .get_by(Match.PREFIX, "audit:").execute())
    all_orders = [{"key": k, **v, "status": statuses.get("status:" + suffix(k, "order:"), "?"),
                   "by": audit.get("audit:" + k, "?")} for k, v in sorted(found.items())]
    config, saves, users, scripts, clients, slow, info = (db.pipeline().admin.get_config().admin.list_saves().admin.users()
                                                          .admin.scripts().admin.clients().admin.slowlog().info().execute())
    return render(request, "admin.html", user, items=items, orders=all_orders, config=config, saves=list(reversed(saves)),
                  users=users, clients=clients, slow=slow, scripts=dataclasses.asdict(scripts), info=info.raw, nodes=list(admins), now_ms=int(time.time() * 1000))


@app.post("/admin/product")
def admin_product(pid: str = Form(...), name: str = Form(...), description: str = Form(""), price: int = Form(...),
                  stock: int = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    check(PRODUCT, pid, "product id (a-z, 0-9, -)")
    product = {"name": name, "description": description}
    try:
        (shop.transaction().check(f"product:{pid}", None).set(f"product:{pid}", product)
         .set(f"price:{pid}", price).set(f"stock:{pid}", stock).execute())
    except TransactionConflictError:
        return redirect("/admin", err=f"{pid} exists already")
    except ScriptingError as e:  # the price_is_cents trigger refused it, so the product was not created either
        return redirect("/admin", err=e.message or str(e))
    return redirect("/admin", msg=f"{pid} added")


@app.post("/admin/price")
def admin_price(pid: str = Form(...), old: str = Form(...), new: str = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    try:
        changed = shop.cas(f"price:{check(PRODUCT, pid, 'product')}", old, new)
    except ScriptingError as e:
        return redirect("/admin", err=e.message or str(e))
    if not changed:
        return redirect("/admin", err=f"The price of {pid} changed meanwhile: reload and try again")
    return redirect("/admin", msg=f"Price of {pid} changed")


@app.post("/admin/restock")
def admin_restock(pid: str = Form(...), n: int = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    left = shop.incr(f"stock:{check(PRODUCT, pid, 'product')}", n)
    return redirect("/admin", msg=f"Stock of {pid}: {left}")


@app.post("/admin/sale")
def admin_sale(pid: str = Form(...), action: str = Form(...), percent: int = Form(10), minutes: int = Form(60),
               _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    key = f"sale:{check(PRODUCT, pid, 'product')}"
    until = int(time.time() * 1000) + minutes * 60_000
    command: Callable[[], object] | None = {"start": lambda: shop.set(key, percent, expire_at=until), "extend": lambda: shop.expireat(key, until),
               "permanent": lambda: shop.persist(key), "end": lambda: shop.delete(key)}.get(action)
    if command is None:
        raise HTTPException(422, "unknown action")
    try:
        if command() is False:  # set returns None, the others False when the key does not exist
            return redirect("/admin", err=f"{pid} has no sale")
    except ScriptingError as e:
        return redirect("/admin", err=e.message or str(e))
    return redirect("/admin", msg=f"Sale on {pid}: {action}")


@app.post("/admin/product/delete")
def admin_product_delete(pid: str = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    if not shop.delete(f"product:{check(PRODUCT, pid, 'product')}"):  # the product_cascade trigger removes the rest
        return redirect("/admin", err=f"No product {pid}")
    return redirect("/admin", msg=f"{pid} deleted, with its price, stock and sale")


@app.post("/admin/orders")
def admin_orders(action: str = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    if action == "ship":
        n = shop.set_by(Match.PREFIX, "status:", "shipped")
        return redirect("/admin", msg=f"{n} orders marked shipped")
    if action == "purge":
        n = sum(shop.pipeline().delete_by(Match.PREFIX, "order:").delete_by(Match.PREFIX, "status:").delete_by(Match.PREFIX, "audit:").execute())
        return redirect("/admin", msg=f"{n} keys deleted")
    raise HTTPException(422, "unknown action")


@app.post("/admin/db")
def admin_db(action: str = Form(...), archive: str = Form(""), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    db = admins["primary"]
    if action == "restore":
        if not re.fullmatch(r"zestdb_archive_[0-9_.-]+\.zip", archive):
            raise HTTPException(422, "invalid archive name")
        db.admin.restore(archive)
        return redirect("/admin", msg=f"Restored {archive}: the replicas get a full sync")
    commands: dict[str, Callable[[], object]] = {"save": db.admin.save, "flush": db.admin.flush, "reload": db.admin.reload,
                "readonly-on": lambda: db.admin.set_config("readOnly", True), "readonly-off": lambda: db.admin.set_config("readOnly", False)}
    if action not in commands:
        raise HTTPException(422, "unknown action")
    commands[action]()
    return redirect("/admin", msg=f"{action}: done")


@app.post("/admin/users")
def admin_users(action: str = Form(...), name: str = Form(...), password: str = Form(""), role: str = Form("write"),
                prefix: str = Form(""), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    check(re.compile(r"[A-Za-z0-9_.-]{1,64}"), name, "user name")
    if role not in ("read", "write", "admin", "replica"):
        raise HTTPException(422, "invalid role")
    admin = admins["primary"].admin
    commands = {"add": lambda: admin.user_add(name, password, role, key_prefix=prefix or None),
                "prefix": lambda: admin.user_prefix(name, prefix or None), "passwd": lambda: admin.user_passwd(name, password),
                "role": lambda: admin.user_role(name, role), "del": lambda: admin.user_del(name)}
    if action not in commands:
        raise HTTPException(422, "unknown action")
    try:
        commands[action]()
    except ValueError as e:  # checked by the client before sending, an empty password for one
        return redirect("/admin", err=str(e))
    return redirect("/admin", msg=f"user {action} {name}: done")


@app.post("/admin/clients")
def admin_clients(id: int = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    if not admins["primary"].admin.clients_kill(id):
        return redirect("/admin", err=f"Connection {id} is closed already")
    return redirect("/admin", msg=f"Connection {id} closed")


@app.post("/admin/script")
def admin_script(action: str = Form(...), _: SessionUser = Depends(require_admin)) -> RedirectResponse:
    if action == "load":
        load_script()
    elif action == "unload":
        admins["primary"].admin.script_del("shop")
    else:
        raise HTTPException(422, "unknown action")
    return redirect("/admin", msg=f"script {action}: done")


# --- admin: JSON API for the live panels ---------------------------------------------------------------------------

class ConsoleCommand(BaseModel):
    node: str
    command: str = Field(min_length=1, max_length=100_000)


class ReplicationTest(BaseModel):
    writes: int = Field(default=1, ge=1, le=100_000)


@app.get("/admin/api/nodes")
def api_nodes(_: SessionUser = Depends(require_admin)) -> list[dict[str, Any]]:
    nodes = []
    for name, db in admins.items():
        start = time.perf_counter()
        try:
            info = db.info().raw
            nodes.append({"node": name, "up": True, "ms": round((time.perf_counter() - start) * 1000, 2), **info["replication"],
                          "keys": info["keys"], "diskBytes": info["diskBytes"], "cacheHitRatio": info["cacheHitRatio"]})
        except ZestError as e:
            nodes.append({"node": name, "up": False, "error": str(e)})
    primary = next((n for n in nodes if n["node"] == "primary" and n["up"]), None)
    for n in nodes:
        if n["up"] and n.get("role") == "replica" and primary:
            n["lag"] = primary["nextSeq"] - n["nextSeq"]
    return nodes


@app.post("/admin/api/console")
def api_console(body: ConsoleCommand, _: SessionUser = Depends(require_admin)) -> dict[str, Any]:
    if body.node not in admins:
        raise HTTPException(422, "unknown node")
    start = time.perf_counter()
    reply = admins[body.node].execute_command(body.command)
    return {"code": int(reply.code), "response": reply.response, "affectedRows": reply.affected_rows,
            "node": body.node, "ms": round((time.perf_counter() - start) * 1000, 2)}


@app.get("/admin/api/live")
async def api_live(_: SessionUser = Depends(require_admin)) -> StreamingResponse:
    """The changes of the shop's keys, as server-sent events."""
    async def messages() -> AsyncIterator[str]:
        page: asyncio.Queue[str] = asyncio.Queue(maxsize=1000)
        live_pages.add(page)
        try:
            yield ": connected\n\n"
            while True:
                yield f"data: {await page.get()}\n\n"
        finally:
            live_pages.discard(page)
    return StreamingResponse(messages(), media_type="text/event-stream", headers={"Cache-Control": "no-cache"})


@app.get("/admin/api/keys")
def api_keys(node: str, prefix: str = "", _: SessionUser = Depends(require_admin)) -> dict[str, Any]:
    if node not in admins or not re.fullmatch(r"[A-Za-z0-9:_.-]{0,64}", prefix):
        raise HTTPException(422, "invalid node or prefix")
    db = admins[node]
    keys = db.keys(Match.PREFIX, prefix, limit=200) if prefix else db.keys(limit=200)
    count = db.count(Match.PREFIX, prefix) if prefix else db.count()
    details = []
    if keys:
        batch = db.pipeline()
        for key in keys:
            batch.get(key, raw=True).ttl(key)
        details = batch.execute()
    return {"count": count, "keys": [{"key": k, "value": details[2 * i], "ttl": details[2 * i + 1]} for i, k in enumerate(keys)]}


def wait_on_replicas(start: float, done: Callable[[Node], bool]) -> dict[str, float | None]:
    """Polls every replica in parallel until done(replica) is true: the milliseconds since `start`, or None after 10 s."""
    results: dict[str, float | None] = {}

    def poll(name: str) -> None:
        while time.perf_counter() - start < 10:
            try:
                if done(admins[name]):
                    results[name] = round((time.perf_counter() - start) * 1000, 2)
                    return
            except ZestError:
                time.sleep(0.05)
        results[name] = None

    threads = [threading.Thread(target=poll, args=(name,)) for name in replica_names]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    return results


@app.post("/admin/api/replication-test")
def api_replication_test(body: ReplicationTest, _: SessionUser = Depends(require_admin)) -> dict[str, Any]:
    """Writes on the primary, then measures when each replica holds the writes."""
    primary = admins["primary"]
    token = secrets.token_hex(8)
    start = time.perf_counter()
    if body.writes == 1:
        primary.set("repltest:last", token)
        acked = (time.perf_counter() - start) * 1000
        replicas = wait_on_replicas(start, lambda db: db.get("repltest:last", raw=True) == token)
    else:
        for i in range(0, body.writes, 1000):
            batch = primary.pipeline()
            for j in range(i, min(i + 1000, body.writes)):
                batch.set(f"repltest:{token}:{j}", token)
            batch.execute()
        acked = (time.perf_counter() - start) * 1000
        target = primary.info().raw["replication"]["nextSeq"]
        replicas = wait_on_replicas(start, lambda db: db.info().raw["replication"]["nextSeq"] >= target)
        primary.delete_by(Match.PREFIX, "repltest:")
    # total_ms counts from the moment the write was sent; after_ack_ms from the primary's reply
    return {"writes": body.writes, "primary_ms": round(acked, 2),
            "replicas": {name: {"total_ms": ms, "after_ack_ms": None if ms is None else round(max(ms - acked, 0), 2)}
                         for name, ms in replicas.items()}}
