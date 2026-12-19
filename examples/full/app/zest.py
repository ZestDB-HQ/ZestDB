"""One zestdb client per node and user, shared by the app's threads.

Every call is recorded in `trace` with its node, return code and duration, so each page can show what it sent.
"""
import contextvars
import enum
import threading
import time
import warnings
from collections.abc import Callable
from typing import TYPE_CHECKING, Any, cast

import zestdb

if TYPE_CHECKING:
    # Node, Batch and Transaction forward every call to the zestdb class: typed as one, mypy checks the calls
    _Client = zestdb.Client
    _Pipeline = zestdb.Pipeline
    _Transaction = zestdb.Transaction
else:
    _Client = _Pipeline = _Transaction = object

# The app talks to the nodes over the Compose network, without TLS
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)

trace: contextvars.ContextVar[list[dict[str, Any]] | None] = contextvars.ContextVar("trace", default=None)


def _show(value: object) -> str:
    return f"{type(value).__name__}.{value.name}" if isinstance(value, enum.Enum) else repr(value)


def _describe(name: str, args: tuple[object, ...], kwargs: dict[str, object]) -> str:
    parts = [_show(a) for a in args] + [f"{k}={_show(v)}" for k, v in kwargs.items()]
    return f"{name}({', '.join(parts)})"[:160]


def _code(result: object) -> int | None:
    if isinstance(result, zestdb.ZestError):
        return result.code
    return int(result.code) if isinstance(result, zestdb.Reply) else 0


def _record(node: str, calls: list[str], results: list[Any], start: float) -> None:
    log = trace.get()
    if log is not None:
        ms = round((time.perf_counter() - start) * 1000, 2)
        log.extend({"node": node, "command": call, "code": _code(result), "ms": ms} for call, result in zip(calls, results))


class _Calls:
    """Runs the methods of `target()` at once and records each call."""

    def __init__(self, node: "Node", target: Callable[[], object], prefix: str = "") -> None:
        self._node, self._target, self._prefix = node, target, prefix

    def __getattr__(self, name: str) -> Callable[..., Any]:
        def call(*args: object, **kwargs: object) -> Any:
            method = getattr(self._target(), name)
            start, result = time.perf_counter(), None
            try:
                result = method(*args, **kwargs)
                return result
            except zestdb.ZestError as e:
                result = e
                raise
            finally:
                _record(self._node.name, [_describe(self._prefix + name, args, kwargs)], [result], start)
        return call


class _Queue:
    """Queues the calls in `target`, a zestdb transaction, pipeline or its `admin`, and remembers them for the trace."""

    def __init__(self, batch: "Batch | Transaction", target: object, prefix: str) -> None:
        self._batch, self._target, self._prefix = batch, target, prefix

    def __getattr__(self, name: str) -> Callable[..., "Batch | Transaction"]:
        def queue(*args: object, **kwargs: object) -> "Batch | Transaction":
            getattr(self._target, name)(*args, **kwargs)
            self._batch.calls.append(_describe(self._prefix + name, args, kwargs))
            return self._batch
        return queue


class Batch(_Pipeline):
    """A zestdb pipeline whose commands are recorded when it runs: they share one round trip."""

    def __init__(self, node: "Node", raise_on_error: bool) -> None:
        self._node = node
        self._pipe = node.client.pipeline(raise_on_error=raise_on_error)
        self.calls: list[str] = []
        self.admin = cast(zestdb.PipelineAdmin, _Queue(self, self._pipe.admin, "admin."))

    if not TYPE_CHECKING:
        def __getattr__(self, name: str) -> Callable[..., "Batch"]:
            return getattr(_Queue(self, self._pipe, ""), name)

    def execute(self) -> list[Any]:
        start, results = time.perf_counter(), []
        try:
            results = self._pipe.execute()
            return results
        except zestdb.ZestError as e:
            results = e.results or []
            raise
        finally:
            _record(self._node.name, self.calls, results, start)
            self.calls = []


class Transaction(_Transaction):
    """A zestdb transaction, recorded as one call when it runs."""

    def __init__(self, node: "Node") -> None:
        self._node = node
        self._transaction = node.client.transaction()
        self.calls: list[str] = []

    if not TYPE_CHECKING:
        def __getattr__(self, name: str) -> Callable[..., "Transaction"]:
            return getattr(_Queue(self, self._transaction, ""), name)

    def execute(self) -> list[Any]:
        start, result = time.perf_counter(), None
        try:
            return self._transaction.execute()
        except zestdb.ZestError as e:
            result = e
            raise
        finally:
            _record(self._node.name, [f"transaction: {', '.join(self.calls)}"], [result], start)
            self.calls = []


class Node(_Client):
    """A node of the cluster, reached as one user. Connects on first use: the node may not be up yet."""

    def __init__(self, name: str, address: str, user: str, password: str) -> None:
        host, port = address.rsplit(":", 1)
        self.name = name
        self._args = (host, int(port), user, password)
        self._client: zestdb.Client | None = None
        self._lock = threading.Lock()
        self._calls = _Calls(self, lambda: self.client)
        self._admin_calls = _Calls(self, lambda: self.client.admin, "admin.")

    @property
    def client(self) -> zestdb.Client:
        with self._lock:
            if self._client is None:
                host, port, user, password = self._args
                self._client = zestdb.connect(host, port=port, username=user, password=password, timeout=5, connect_timeout=5)
            return self._client

    @property
    def admin(self) -> zestdb.Admin:
        return cast(zestdb.Admin, self._admin_calls)

    if not TYPE_CHECKING:
        def __getattr__(self, name: str) -> Callable[..., Any]:
            return getattr(self._calls, name)

    def pipeline(self, *, raise_on_error: bool = True) -> Batch:
        return Batch(self, raise_on_error)

    def transaction(self) -> Transaction:
        return Transaction(self)
