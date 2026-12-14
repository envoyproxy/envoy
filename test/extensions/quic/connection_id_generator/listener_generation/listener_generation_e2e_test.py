"""End to end tests of the listener_generation QUIC connection ID generator.

Need CAP_BPF and a writable directory on a bpffs, $ENVOY_TEST_BPFFS (default
/sys/fs/bpf). Without them the tests are skipped.
"""

import argparse
import asyncio
import contextlib
import ctypes
import json
import logging
import os
import pathlib
import platform
import random
import re
import shutil
import socket
import ssl
import struct
import sys
import tempfile
from datetime import datetime, timedelta
from typing import Awaitable, Callable, Self
import unittest

from aiohttp import ClientSession, client_exceptions, web
from aioquic.asyncio.client import connect
from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.h3.connection import H3_ALPN, H3Connection
from aioquic.h3.events import DataReceived, HeadersReceived
from aioquic.quic.configuration import QuicConfiguration

STARTUP_TOLERANCE_SECONDS = 6
REQUEST_TIMEOUT_SECONDS = 3
CONCURRENCY = 2
# Long enough to rotate, rebind and echo on a connection of the draining listener.
DRAIN_TIME_SECONDS = 6
WARMING_SECONDS = 5
PROBES = 20

_HOST_PREFIX = f"127.{random.randrange(0, 256)}.{random.randrange(0, 256)}"
HOST_A = f"{_HOST_PREFIX}.{random.randrange(1, 127)}"
HOST_B = f"{_HOST_PREFIX}.{random.randrange(128, 255)}"
QUIC_PORT = 54331
ADMIN_PORT = 54332
UPSTREAM_PORT = 54333
SOCKET_PATH = f"@envoy_listener_generation_socket_{os.getpid()}"

CID_LENGTH = 10
CID_RANDOM_LENGTH = 8
PROGRAM_PINS = {"prog", "generations", "routing", "cid_key"}

_BPF_SYSCALL = {"x86_64": 321, "aarch64": 280}
_BPF_MAP_LOOKUP_ELEM = 1
_BPF_OBJ_GET = 7
_CAP_BPF = 39
_libc = ctypes.CDLL(None, use_errno=True)

log = logging.getLogger()
log.level = logging.INFO
log.addHandler(logging.StreamHandler(sys.stdout))


def _has_cap_bpf() -> bool:
    status = pathlib.Path("/proc/self/status").read_text()
    effective = int(re.search(r"^CapEff:\s*([0-9a-f]+)$", status, re.MULTILINE).group(1), 16)
    return bool(effective >> _CAP_BPF & 1)


def _bpf(command: int, attr: ctypes.Array) -> int:
    result = _libc.syscall(_BPF_SYSCALL[platform.machine()], command, attr, len(attr))
    if result < 0:
        errno = ctypes.get_errno()
        raise OSError(errno, os.strerror(errno))
    return result


def read_cid_key(pin: pathlib.Path) -> tuple[int, int]:
    """Reads the SipHash key of the connection IDs from the pinned cid_key map."""
    path = ctypes.create_string_buffer(os.fsencode(pin))
    fd = _bpf(_BPF_OBJ_GET,
              ctypes.create_string_buffer(struct.pack("=QII", ctypes.addressof(path), 0, 0), 128))
    try:
        index = ctypes.create_string_buffer(4)
        value = ctypes.create_string_buffer(16)
        _bpf(
            _BPF_MAP_LOOKUP_ELEM,
            ctypes.create_string_buffer(
                struct.pack("=I4xQQQ", fd, ctypes.addressof(index), ctypes.addressof(value), 0),
                128))
        return struct.unpack("=QQ", value.raw)
    finally:
        os.close(fd)


def siphash13(key: tuple[int, int], data: bytes) -> int:
    mask = (1 << 64) - 1
    k0, k1 = key
    v = [
        k0 ^ 0x736f6d6570736575, k1 ^ 0x646f72616e646f6d, k0 ^ 0x6c7967656e657261,
        k1 ^ 0x7465646279746573
    ]

    def rotl(x: int, b: int) -> int:
        return ((x << b) | (x >> (64 - b))) & mask

    def sipround() -> None:
        v[0] = (v[0] + v[1]) & mask
        v[1] = rotl(v[1], 13) ^ v[0]
        v[0] = rotl(v[0], 32)
        v[2] = (v[2] + v[3]) & mask
        v[3] = rotl(v[3], 16) ^ v[2]
        v[0] = (v[0] + v[3]) & mask
        v[3] = rotl(v[3], 21) ^ v[0]
        v[2] = (v[2] + v[1]) & mask
        v[1] = rotl(v[1], 17) ^ v[2]
        v[2] = rotl(v[2], 32)

    tail = len(data) % 8
    for i in range(0, len(data) - tail, 8):
        m = int.from_bytes(data[i:i + 8], "little")
        v[3] ^= m
        sipround()
        v[0] ^= m
    b = ((len(data) & 0xff) << 56) | int.from_bytes(data[len(data) - tail:], "little")
    v[3] ^= b
    sipround()
    v[0] ^= b
    v[2] ^= 0xff
    for _ in range(3):
        sipround()
    return v[0] ^ v[1] ^ v[2] ^ v[3]


def cid_routing(key: tuple[int, int], cid: bytes) -> tuple[int, int] | None:
    """(generation, worker) of a connection ID the server issued, see routing_config.h."""
    if len(cid) != CID_LENGTH:
        return None
    h = siphash13(key, cid[:CID_RANDOM_LENGTH])
    return cid[CID_RANDOM_LENGTH] ^ ((h >> 8) & 0xff), cid[CID_RANDOM_LENGTH + 1] ^ (h & 0xff)


class H3Client(QuicConnectionProtocol):

    def __init__(self, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self._http = H3Connection(self._quic)
        self._headers: dict[int, asyncio.Future[dict[str, str]]] = {}
        self._data: dict[int, asyncio.Queue[bytes]] = {}
        self._server_cids: set[bytes] = set()

    def quic_event_received(self, event) -> None:
        for h3_event in self._http.handle_event(event):
            if isinstance(h3_event, HeadersReceived):
                future = self._headers.get(h3_event.stream_id)
                if future is not None and not future.done():
                    future.set_result({k.decode(): v.decode() for k, v in h3_event.headers})
            elif isinstance(h3_event, DataReceived):
                queue = self._data.get(h3_event.stream_id)
                if queue is not None:
                    queue.put_nowait(h3_event.data)
                    if h3_event.stream_ended:
                        queue.put_nowait(b"")

    def datagram_received(self, data, addr) -> None:
        super().datagram_received(data, addr)
        quic = self._quic
        for peer_cid in [quic._peer_cid] + list(quic._peer_cid_available):
            if peer_cid.sequence_number is not None:
                self._server_cids.add(peer_cid.cid)

    async def wait_connected(self) -> None:
        try:
            await super().wait_connected()
        except asyncio.CancelledError:
            # Otherwise asyncio logs the ConnectionError aioquic sets when the connection closes.
            if self._connected_waiter is not None:
                self._connected_waiter.add_done_callback(lambda f: f.cancelled() or f.exception())
            raise

    async def wait_closed(self) -> None:
        # connect() doesn't close the socket rebind() opened.
        try:
            await super().wait_closed()
        finally:
            self._transport.close()

    def routing(self, key: tuple[int, int]) -> set[tuple[int, int] | None]:
        """(generation, worker) of every connection ID the server issued."""
        return {cid_routing(key, cid) for cid in self._server_cids}

    def request(self, method: str, path: str, end_stream: bool) -> int:
        stream_id = self._quic.get_next_available_stream_id()
        self._headers[stream_id] = asyncio.get_running_loop().create_future()
        self._data[stream_id] = asyncio.Queue()
        self._http.send_headers(
            stream_id,
            [(b":method", method.encode()), (b":scheme", b"https"), (b":authority", b"test"),
             (b":path", path.encode())],
            end_stream=end_stream)
        self.transmit()
        return stream_id

    async def headers(self, stream_id: int) -> dict[str, str]:
        return await asyncio.wait_for(self._headers[stream_id], REQUEST_TIMEOUT_SECONDS)

    def send(self, stream_id: int, data: bytes, end_stream: bool = False) -> None:
        self._http.send_data(stream_id, data, end_stream)
        self.transmit()

    async def read(self, stream_id: int, size: int) -> bytes:
        """Reads at least size bytes, or less if the stream ends."""
        data = b""
        async with asyncio.timeout(REQUEST_TIMEOUT_SECONDS):
            while len(data) < size:
                chunk = await self._data[stream_id].get()
                if not chunk:
                    break
                data += chunk
        return data

    def rotate_cid(self) -> None:
        self._quic.change_connection_id()
        self.transmit()

    async def rebind(self) -> None:
        """Moves the connection to a new local port, like a NAT rebinding."""
        old = self._transport
        sock = socket.socket(old.get_extra_info("socket").family, socket.SOCK_DGRAM)
        sock.bind((old.get_extra_info("sockname")[0], 0))
        await self._loop.create_datagram_endpoint(lambda: self, sock=sock)
        old.close()
        self._quic.send_ping(0)
        self.transmit()


class GatedTransport:
    """Sends the first datagram, then drops the others until opened."""

    def __init__(self, transport: asyncio.DatagramTransport) -> None:
        self._transport = transport
        self._sent_first = False
        self.open = False

    def sendto(self, data: bytes, addr=None) -> None:
        if self.open or not self._sent_first:
            self._sent_first = True
            self._transport.sendto(data, addr)

    def __getattr__(self, name: str):
        return getattr(self._transport, name)


class SplitHelloClient(H3Client):
    """Sends only the first packet of its client hello until let through."""

    def connection_made(self, transport) -> None:
        self.gate = GatedTransport(transport)
        super().connection_made(self.gate)

    def server_answered(self) -> bool:
        return self._quic._peer_cid.sequence_number is not None

    def let_through(self) -> None:
        self.gate.open = True
        # Resends the rest of the client hello now rather than after a backed off timeout: the
        # server drops a partial client hello after 5 seconds.
        self._quic._loss.reschedule_data(now=self._loop.time())
        self.transmit()


def _quic_configuration() -> QuicConfiguration:
    configuration = QuicConfiguration(is_client=True, alpn_protocols=H3_ALPN)
    configuration.verify_mode = ssl.CERT_NONE
    return configuration


def _split_hello_configuration() -> QuicConfiguration:
    """Pads the client hello with protocols past one Initial packet."""
    configuration = _quic_configuration()
    configuration.alpn_protocols = H3_ALPN + [f"padding-{i}-" + "x" * 200 for i in range(8)]
    return configuration


def _connect(host: str):
    return connect(
        host, QUIC_PORT, configuration=_quic_configuration(), create_protocol=H3Client)


async def probe(host: str, key: tuple[int, int]) -> tuple[int, int]:
    """Opens a connection, makes one request and returns its (generation, worker)."""
    async with asyncio.timeout(REQUEST_TIMEOUT_SECONDS):
        async with _connect(host) as client:
            await client.headers(client.request("GET", "/", end_stream=True))
            routing = client.routing(key)
    assert len(routing) == 1, f"connection ids of one connection route to {routing}"
    (generation_worker,) = routing
    assert generation_worker is not None, "not a listener_generation connection id"
    assert generation_worker[1] < CONCURRENCY, f"worker {generation_worker[1]} out of range"
    return generation_worker


async def try_probe(host: str, key: tuple[int, int] | None) -> tuple[int, int] | None:
    if key is None:
        return None
    try:
        return await probe(host, key)
    except (TimeoutError, ConnectionError):
        return None


class Hold:
    """A connection with a request whose body the upstream echoes back as it arrives."""

    @classmethod
    async def open(cls, stack: contextlib.AsyncExitStack, host: str, key: tuple[int, int]) -> Self:
        client = await stack.enter_async_context(_connect(host))
        hold = cls(client, client.request("POST", "/echo", end_stream=False), key)
        await hold.echo(b"opened")
        (hold.routing,) = client.routing(key)
        return hold

    def __init__(self, client: H3Client, stream_id: int, key: tuple[int, int]) -> None:
        self.client = client
        self.stream_id = stream_id
        self.key = key
        self.routing: tuple[int, int] | None = None

    async def echo(self, data: bytes) -> None:
        self.client.send(self.stream_id, data)
        received = await self.client.read(self.stream_id, len(data))
        assert received == data, f"sent {data!r}, echoed {received!r}"

    async def move_and_echo(self) -> None:
        """Rotates the connection ID and the client port, both only routable by connection ID."""
        self.client.rotate_cid()
        await self.client.rebind()
        await self.echo(b"moved")
        routing = self.client.routing(self.key)
        assert routing == {self.routing}, routing

    async def finish(self) -> None:
        self.client.send(self.stream_id, b"", end_stream=True)
        assert await self.client.read(self.stream_id, 1) == b""


class Upstream:

    def __init__(self) -> None:
        self.app = web.Application()
        self.app.add_routes([web.get("/", self.ok), web.post("/echo", self.echo)])

    async def start(self) -> None:
        self.runner = web.AppRunner(self.app, handle_signals=False)
        await self.runner.setup()
        await web.TCPSite(self.runner, host=HOST_A, port=UPSTREAM_PORT).start()

    async def stop(self) -> None:
        await self.runner.shutdown()
        await self.runner.cleanup()

    async def ok(self, request: web.Request) -> web.Response:
        return web.Response(text="ok")

    async def echo(self, request: web.Request) -> web.StreamResponse:
        response = web.StreamResponse()
        await response.prepare(request)
        async for chunk in request.content.iter_any():
            await response.write(chunk)
        await response.write_eof()
        return response


def _udp_address(host: str) -> dict:
    return {"socket_address": {"protocol": "UDP", "address": host, "port_value": QUIC_PORT}}


def _socket_address(host: str, port: int) -> dict:
    return {"socket_address": {"address": host, "port_value": port}}


def _cluster(name: str, host: str, port: int) -> dict:
    return {
        "name": name,
        "type": "STATIC",
        "connect_timeout": "1s",
        "load_assignment": {
            "cluster_name": name,
            "endpoints": [{
                "lb_endpoints": [{
                    "endpoint": {
                        "address": _socket_address(host, port)
                    }
                }]
            }],
        },
    }


class IntegrationTest(unittest.IsolatedAsyncioTestCase):
    envoy_binary: pathlib.Path
    server_cert: pathlib.Path
    server_key: pathlib.Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.bpffs = pathlib.Path(os.environ.get("ENVOY_TEST_BPFFS", "/sys/fs/bpf"))
        # The BPF CI job sets ENVOY_BPF_REQUIRED, so that a broken setup fails instead of skipping.
        unavailable = unittest.SkipTest if "ENVOY_BPF_REQUIRED" not in os.environ else RuntimeError
        if not _has_cap_bpf():
            raise unavailable("needs CAP_BPF")
        if not os.access(cls.bpffs, os.W_OK):
            raise unavailable(f"needs write access to the bpffs directory {cls.bpffs}")

    async def asyncSetUp(self) -> None:
        await super().asyncSetUp()
        tmpdir = pathlib.Path(
            tempfile.mkdtemp(prefix=f"{self._testMethodName}_", dir=os.environ.get("TEST_TMPDIR")))
        self.addCleanup(shutil.rmtree, tmpdir, ignore_errors=True)
        self.lds_dir = tmpdir / "lds"
        self.lds_dir.mkdir()
        self.bootstrap_path = tmpdir / "bootstrap.yaml"
        self.base_id_path = tmpdir / "base_id.txt"
        self.pin_dir = self.bpffs / f"envoy_test_{os.getpid()}_{self._testMethodName}"
        self.addCleanup(shutil.rmtree, self.pin_dir, ignore_errors=True)
        self.lds_version = 0
        self._write_json(self.bootstrap_path, self._bootstrap(dynamic=True))
        self.upstream = Upstream()
        await self.upstream.start()
        self.stack = contextlib.AsyncExitStack()

    async def asyncTearDown(self) -> None:
        await self.stack.aclose()
        await self.upstream.stop()
        await super().asyncTearDown()

    @staticmethod
    def _write_json(path: pathlib.Path, content: dict) -> None:
        # JSON is YAML; renamed so that the LDS directory watch never sees a partial file.
        tmp = path.with_name(f".{path.name}.tmp")
        tmp.write_text(json.dumps(content, indent=2))
        os.replace(tmp, path)

    def _listener(
            self,
            name: str = "quic",
            hosts: tuple[str, ...] = (HOST_A,),
            revision: int = 0,
            chain_revision: int = 0,
            warming_seconds: int = 0) -> dict:
        """A change of revision is a full update, of chain_revision only an in place one."""
        if warming_seconds:
            # A new route config from a server that never answers keeps the listener warming.
            route = {
                "rds": {
                    "route_config_name": f"{name}_{revision}",
                    "config_source": {
                        "resource_api_version": "V3",
                        "initial_fetch_timeout": f"{warming_seconds}s",
                        "api_config_source": {
                            "api_type": "GRPC",
                            "transport_api_version": "V3",
                            "grpc_services": [{
                                "envoy_grpc": {
                                    "cluster_name": "unreachable"
                                }
                            }],
                        },
                    },
                }
            }
        else:
            route = {
                "route_config": {
                    "virtual_hosts": [{
                        "name": "upstream",
                        "domains": ["*"],
                        "routes": [{
                            "match": {
                                "prefix": "/"
                            },
                            "route": {
                                "cluster": "upstream",
                                "timeout": "0s"
                            }
                        }],
                    }]
                }
            }
        return {
            "@type": "type.googleapis.com/envoy.config.listener.v3.Listener",
            "name": name,
            "per_connection_buffer_limit_bytes": 1048576 + revision,
            "address": _udp_address(hosts[0]),
            "additional_addresses": [{
                "address": _udp_address(host)
            } for host in hosts[1:]],
            "enable_reuse_port": True,
            "udp_listener_config": {
                "quic_options": {
                    "connection_id_generator_config": {
                        "name": "envoy.quic.connection_id_generator.listener_generation",
                        "typed_config": {
                            "@type":
                                "type.googleapis.com/envoy.extensions.quic.connection_id_generator.listener_generation.v3.Config",
                            "bpffs_pin_dir":
                                str(self.pin_dir),
                        },
                    }
                }
            },
            "filter_chains": [{
                "transport_socket": {
                    "name": "envoy.transport_sockets.quic",
                    "typed_config": {
                        "@type":
                            "type.googleapis.com/envoy.extensions.transport_sockets.quic.v3.QuicDownstreamTransport",
                        "downstream_tls_context": {
                            "common_tls_context": {
                                "tls_certificates": [{
                                    "certificate_chain": {
                                        "filename": str(self.server_cert)
                                    },
                                    "private_key": {
                                        "filename": str(self.server_key)
                                    },
                                }]
                            }
                        },
                    },
                },
                "filters": [{
                    "name": "envoy.filters.network.http_connection_manager",
                    "typed_config": {
                        "@type":
                            "type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager",
                        "codec_type": "HTTP3",
                        "stat_prefix": f"{name}_{chain_revision}",
                        **route,
                        "http_filters": [{
                            "name": "envoy.filters.http.router",
                            "typed_config": {
                                "@type":
                                    "type.googleapis.com/envoy.extensions.filters.http.router.v3.Router"
                            },
                        }],
                    },
                }],
            }],
        }

    def _bootstrap(self, dynamic: bool, lds_dir: pathlib.Path | None = None) -> dict:
        lds_dir = lds_dir or self.lds_dir
        bootstrap = {
            "node": {
                "id": "test",
                "cluster": "test"
            },
            "admin": {
                "address": _socket_address(HOST_A, ADMIN_PORT)
            },
            "static_resources": {
                "clusters": [
                    _cluster("upstream", HOST_A, UPSTREAM_PORT),
                    # Nothing listens on the discard port.
                    _cluster("unreachable", HOST_A, 9),
                ]
            },
        }
        if dynamic:
            bootstrap["dynamic_resources"] = {
                "lds_config": {
                    "resource_api_version": "V3",
                    "path_config_source": {
                        "path": str(lds_dir / "lds.yaml"),
                        "watched_directory": {
                            "path": str(lds_dir)
                        },
                    },
                }
            }
        else:
            listener = self._listener()
            del listener["@type"]
            bootstrap["static_resources"]["listeners"] = [listener]
        return bootstrap

    def _write_lds(self, *listeners: dict, lds_dir: pathlib.Path | None = None) -> None:
        self.lds_version += 1
        self._write_json((lds_dir or self.lds_dir) / "lds.yaml", {
            "version_info": str(self.lds_version),
            "resources": list(listeners)
        })

    async def _start_envoy(
            self,
            epoch: int,
            *args: str,
            bootstrap: pathlib.Path | None = None) -> asyncio.subprocess.Process:
        if epoch == 0 and not self.base_id_path.exists():
            args += ("--use-dynamic-base-id", "--base-id-path", str(self.base_id_path))
        else:
            args += ("--base-id", str(self.base_id))
        log.info(f"starting envoy epoch {epoch}")
        process = await asyncio.create_subprocess_exec(
            self.envoy_binary,
            "--restart-epoch",
            str(epoch),
            "--concurrency",
            str(CONCURRENCY),
            "--drain-time-s",
            str(DRAIN_TIME_SECONDS),
            "--parent-shutdown-time-s",
            str(DRAIN_TIME_SECONDS * 2),
            "--socket-path",
            SOCKET_PATH,
            "--socket-mode",
            "0",
            "-c",
            str(bootstrap or self.bootstrap_path),
            *args,
        )
        self.stack.push_async_callback(_terminate_process, process)
        await self._wait_for_epoch(epoch)
        return process

    @property
    def base_id(self) -> int:
        return int(self.base_id_path.read_text())

    async def _admin(self, path: str) -> str:
        async with ClientSession() as session:
            async with session.get(f"http://{HOST_A}:{ADMIN_PORT}/{path}") as response:
                return await response.text()

    async def _wait_for(self, condition: Callable[[], Awaitable[bool]], what: str,
                        timeout: float = STARTUP_TOLERANCE_SECONDS) -> None:
        deadline = datetime.now() + timedelta(seconds=timeout)
        while datetime.now() < deadline:
            try:
                if await condition():
                    return
            except client_exceptions.ClientConnectorError:
                pass
            await asyncio.sleep(0.2)
        self.fail(f"timed out waiting for {what}")

    async def _wait_for_epoch(self, epoch: int) -> None:

        async def started() -> bool:
            return f'"restart_epoch": {epoch}' in await self._admin("server_info")

        await self._wait_for(started, f"restart epoch {epoch}")

    async def _stat(self, name: str) -> int:
        text = await self._admin(f"stats?filter=^{re.escape(name)}$")
        match = re.search(rf"^{re.escape(name)}: (\d+)$", text, re.MULTILINE)
        return int(match.group(1)) if match else 0

    async def _wait_for_stat(self, name: str, value: int) -> None:

        async def reached() -> bool:
            return await self._stat(name) == value

        await self._wait_for(reached, f"{name} == {value}")

    async def _wait_for_generation(
            self, host: str, generation: int, timeout: float = STARTUP_TOLERANCE_SECONDS) -> None:
        """Waits for new connections to get the generation, then requires all of them to."""

        await self._wait_for_published(host, generation, timeout)
        await self._assert_generation(host, generation)

    async def _wait_for_published(
            self, host: str, generation: int, timeout: float = STARTUP_TOLERANCE_SECONDS) -> None:
        """Waits for a new connection to get the generation."""

        async def reached() -> bool:
            result = await try_probe(host, self._cid_key(host))
            return result is not None and result[0] == generation

        await self._wait_for(reached, f"generation {generation} on {host}", timeout)

    async def _assert_generation(self, host: str, generation: int) -> set[int]:
        """Probes, requires the generation on all connections, returns the workers seen."""
        key = self._cid_key(host)
        workers = set()
        for _ in range(PROBES):
            probed_generation, worker = await probe(host, key)
            self.assertEqual(probed_generation, generation, host)
            workers.add(worker)
        return workers

    def _pin_group(self, host: str) -> pathlib.Path:
        network_namespace = os.stat("/proc/self/ns/net").st_ino
        return (self.pin_dir / str(self.base_id) / f"net:[{network_namespace}]" /
                f"{host.replace('.', '_')}:{QUIC_PORT}")

    def _pins(self, host: str) -> set[str]:
        return set(os.listdir(self._pin_group(host)))

    def _cid_key(self, host: str) -> tuple[int, int] | None:
        """The connection ID key of the host, None until pinned."""
        try:
            return read_cid_key(self._pin_group(host) / "cid_key")
        except (OSError, ValueError):
            return None

    async def _split_client_hello(self, publish: Callable[[], Awaitable[None]]) -> None:
        """Holds back the rest of a client hello on HOST_A while generation 2 is published.

        The rest goes in Initial packets, which the 4-tuple routes to generation 2 whatever their
        connection ID, so neither generation gets the whole client hello: an accepted loss.
        """
        async with connect(
                HOST_A, QUIC_PORT, configuration=_split_hello_configuration(),
                create_protocol=SplitHelloClient, wait_connected=False) as client:
            client.transmit()

            # Generation 1 buffers the first packet and acknowledges it from its connection ID,
            # which the client switches to.
            async def answered() -> bool:
                return client.server_answered()

            await self._wait_for(answered, "the first packet acknowledged", REQUEST_TIMEOUT_SECONDS)
            await publish()
            client.let_through()
            with self.assertRaises(TimeoutError):
                await asyncio.wait_for(client.wait_connected(), REQUEST_TIMEOUT_SECONDS)

    async def test_first_start(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        self.assertEqual(await self._assert_generation(HOST_A, 1), set(range(CONCURRENCY)))
        self.assertEqual(self._pins(HOST_A), PROGRAM_PINS | {"generation_1"})

    async def test_hot_restart(self) -> None:
        self._write_lds(self._listener())
        parent = await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        hold = await Hold.open(self.stack, HOST_A, self._cid_key(HOST_A))
        await self._start_envoy(1)
        await self._wait_for_generation(HOST_A, 2)
        self.assertEqual(hold.routing[0], 1)
        await hold.move_and_echo()
        await hold.finish()
        self.assertEqual(self._pins(HOST_A), PROGRAM_PINS | {"generation_1", "generation_2"})
        await parent.wait()
        await self._assert_generation(HOST_A, 2)

    async def test_parent_lds_update_while_child_starts(self) -> None:
        # The child warms on its own LDS, so the parent applies an LDS update while the child exists.
        child_lds_dir = self.lds_dir.with_name("child_lds")
        child_lds_dir.mkdir()
        child_bootstrap = self.bootstrap_path.with_name("child_bootstrap.yaml")
        self._write_json(child_bootstrap, self._bootstrap(dynamic=True, lds_dir=child_lds_dir))
        self._write_lds(self._listener())
        self._write_lds(self._listener(warming_seconds=WARMING_SECONDS), lds_dir=child_lds_dir)
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        await self._start_envoy(1, bootstrap=child_bootstrap)

        # The child claimed generation 2. The parent's update claims 3 and serves new connections
        # until the child publishes, after which the parent's publishes leave them with the child.
        self._write_lds(self._listener(revision=1))
        await self._wait_for_generation(HOST_A, 3)
        await self._wait_for_generation(HOST_A, 2, WARMING_SECONDS + STARTUP_TOLERANCE_SECONDS)

    async def test_split_client_hello_across_lds_update_is_lost(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)

        async def publish() -> None:
            self._write_lds(self._listener(revision=1))
            await self._wait_for_published(HOST_A, 2)

        await self._split_client_hello(publish)

    async def test_split_client_hello_across_hot_restart_is_lost(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)

        async def publish() -> None:
            await self._start_envoy(1)
            await self._wait_for_published(HOST_A, 2)

        await self._split_client_hello(publish)

    async def test_hot_restart_dead_parent(self) -> None:
        self._write_lds(self._listener())
        parent = await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        await _terminate_process(parent)
        await self._start_envoy(1, "--skip-hot-restart-on-no-parent")
        await self._wait_for_generation(HOST_A, 2)

    async def test_restart_from_leftover_pins(self) -> None:
        self._write_lds(self._listener())
        for generation in (1, 2, 3):
            process = await self._start_envoy(0)
            await self._wait_for_generation(HOST_A, generation)
            await _terminate_process(process)
        self.assertEqual(
            self._pins(HOST_A), PROGRAM_PINS | {"generation_1", "generation_2", "generation_3"})

    async def test_restart_after_hot_restart(self) -> None:
        self._write_lds(self._listener())
        parent = await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        child = await self._start_envoy(1)
        await self._wait_for_generation(HOST_A, 2)
        await _terminate_process(child)
        await _terminate_process(parent)
        # Epoch 1 published last, epoch 0 publishes over it since it no longer serves.
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 3)

    async def test_lds_full_update(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        hold = await Hold.open(self.stack, HOST_A, self._cid_key(HOST_A))
        self._write_lds(self._listener(revision=1))
        await self._wait_for_stat("listener_manager.listener_modified", 1)
        await self._wait_for_generation(HOST_A, 2)
        await hold.move_and_echo()
        await hold.finish()

    async def test_lds_in_place_update(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        hold = await Hold.open(self.stack, HOST_A, self._cid_key(HOST_A))
        self._write_lds(self._listener(chain_revision=1))
        await self._wait_for_stat("listener_manager.listener_in_place_updated", 1)
        await self._assert_generation(HOST_A, 1)
        await hold.move_and_echo()
        await hold.finish()
        self.assertEqual(self._pins(HOST_A), PROGRAM_PINS | {"generation_1"})

    async def test_lds_new_address(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        hold = await Hold.open(self.stack, HOST_A, self._cid_key(HOST_A))
        self._write_lds(self._listener(hosts=(HOST_A, HOST_B)))
        await self._wait_for_stat("listener_manager.listener_modified", 1)
        await self._wait_for_generation(HOST_A, 2)
        await self._wait_for_generation(HOST_B, 1)
        self.assertEqual(self._pins(HOST_B), PROGRAM_PINS | {"generation_1"})
        await hold.move_and_echo()
        await hold.finish()

    async def test_lds_add_remove_listener(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        added = await self._stat("listener_manager.listener_added")
        self._write_lds(self._listener(), self._listener(name="quic_b", hosts=(HOST_B,)))
        await self._wait_for_stat("listener_manager.listener_added", added + 1)
        await self._wait_for_generation(HOST_B, 1)
        await self._assert_generation(HOST_A, 1)

        hold = await Hold.open(self.stack, HOST_B, self._cid_key(HOST_B))
        self._write_lds(self._listener())
        await self._wait_for_stat("listener_manager.listener_removed", 1)
        await hold.move_and_echo()
        await hold.finish()

        key_b = self._cid_key(HOST_B)

        async def stopped_answering() -> bool:
            return await try_probe(HOST_B, key_b) is None

        await self._wait_for(
            stopped_answering, f"{HOST_B} to stop answering",
            DRAIN_TIME_SECONDS + STARTUP_TOLERANCE_SECONDS)
        await self._assert_generation(HOST_A, 1)

    async def test_lds_warming(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        self._write_lds(self._listener(revision=1, warming_seconds=WARMING_SECONDS))
        await self._wait_for_stat("listener_manager.total_listeners_warming", 1)
        # Published only once the warmed listener takes over.
        await self._assert_generation(HOST_A, 1)
        await self._wait_for_generation(
            HOST_A, 2, WARMING_SECONDS + STARTUP_TOLERANCE_SECONDS)
        self.assertEqual(await self._stat("listener_manager.total_listeners_warming"), 0)

    async def test_lds_warming_replaced(self) -> None:
        self._write_lds(self._listener())
        await self._start_envoy(0)
        await self._wait_for_generation(HOST_A, 1)
        self._write_lds(self._listener(revision=1, warming_seconds=60))
        await self._wait_for_stat("listener_manager.total_listeners_warming", 1)
        await self._assert_generation(HOST_A, 1)
        self._write_lds(self._listener(revision=2))
        # The replaced warming listener took generation 2.
        await self._wait_for_generation(HOST_A, 3)
        self.assertEqual(await self._stat("listener_manager.total_listeners_warming"), 0)

    async def test_validate_mode(self) -> None:
        self._write_json(self.bootstrap_path, self._bootstrap(dynamic=False))
        process = await asyncio.create_subprocess_exec(
            self.envoy_binary, "--mode", "validate", "-c", str(self.bootstrap_path))
        self.assertEqual(await process.wait(), 0)
        self.assertFalse(self.pin_dir.exists())


async def _terminate_process(process: asyncio.subprocess.Process) -> None:
    if process.returncode is not None:
        return
    try:
        process.terminate()
    except ProcessLookupError:
        return
    try:
        await asyncio.wait_for(process.wait(), timeout=5)
    except asyncio.TimeoutError:
        process.kill()
        await process.wait()


def main():
    parser = argparse.ArgumentParser(description="listener_generation integration test")
    parser.add_argument("--envoy-binary", type=str, required=True)
    parser.add_argument("--server-cert", type=str, required=True)
    parser.add_argument("--server-key", type=str, required=True)
    # unittest also parses some args, so we strip out the ones we're using
    # and leave the rest for unittest to consume.
    (args, sys.argv[1:]) = parser.parse_known_args()
    IntegrationTest.envoy_binary = pathlib.Path(args.envoy_binary).absolute()
    IntegrationTest.server_cert = pathlib.Path(args.server_cert).absolute()
    IntegrationTest.server_key = pathlib.Path(args.server_key).absolute()
    unittest.main()


if __name__ == "__main__":
    main()
