"""Loopback TLS gateway for the Windows MSI and Linux systemd upgrade checks."""

import argparse
import asyncio
import hashlib
import hmac
import json
from pathlib import Path
import re
import secrets
import ssl
import struct

from google.protobuf.message import DecodeError
from schemas import control_pb2 as control, logs_pb2 as logs, session_pb2 as session, update_pb2 as update


PROTOCOL_VERSION = 1
RECORD_LIMIT = 64 * 1024
PACKAGE_LIMIT = 256 * 1024 * 1024
CHUNK_SIZE = 32 * 1024


def write_output(path, contents):
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(contents, encoding="utf-8")
    temporary.replace(path)


async def read_record(reader, limit):
    header = await reader.readexactly(4)
    size = struct.unpack("!I", header)[0]
    if size == 0 or size > limit:
        raise ValueError("Invalid native record size")
    return await reader.readexactly(size)


async def write_record(writer, data):
    writer.write(struct.pack("!I", len(data)) + data)
    await writer.drain()


async def write_message(writer, message):
    await write_record(writer, message.SerializeToString())


class UpdateGateway:
    def __init__(self, options):
        self.options = options
        self.enrollment_code = options.enrollment_code_file.read_bytes().strip()
        if not re.fullmatch(rb"[0-9a-f]{64}", self.enrollment_code):
            raise ValueError("Expected a fresh 64-character test enrollment code")
        self.device_id = "d-" + secrets.token_hex(32)
        self.credential = secrets.token_hex(32).encode("ascii")
        self.enrolled = False
        size = options.package.stat().st_size
        if not 0 < size <= PACKAGE_LIMIT:
            raise ValueError("Test installer has an invalid size")
        self.package = options.package.read_bytes()
        self.update = update.AgentUpdate(
            version=options.to_version,
            sha256=hashlib.sha256(self.package).hexdigest(),
            size=len(self.package),
        )
        self.finished = asyncio.Event()
        self.succeeded = False
        self.attempts = 0
        self.awaiting_resume = False
        self.downloading = False
        self.download_verified = False
        self.connected_version = None

    def result(self, status, exit_code, reason=None):
        return {
            "status": status,
            "from_version": self.options.from_version,
            "to_version": self.options.to_version,
            "exit_code": exit_code,
            "download_verified": self.download_verified,
            "same_device": self.connected_version is not None,
            "version": self.connected_version,
            "update_attempts": self.attempts,
            "reason": reason,
        }

    def finish(self, status, exit_code=None, reason=None):
        if self.finished.is_set():
            return
        result = self.result(status, exit_code, reason)
        if self.options.expected_failure_code is not None and not self.options.legacy_result_file.exists():
            write_output(self.options.legacy_result_file, json.dumps(result))
        write_output(self.options.result_file, json.dumps(result))
        self.succeeded = status == "updated"
        self.finished.set()

    def handle_baseline_log(self, entry, version):
        # The published MSI predates operation IDs. Only its known failure
        # starts the repaired-baseline fixture; logs never prove success.
        if (
            self.attempts == 1
            and not self.awaiting_resume
            and version == self.options.from_version
            and entry.event == logs.AgentLog.UPDATE_FAILED
            and entry.exit_code == self.options.expected_failure_code
        ):
            print(f"{version} UPDATE_FAILED exit_code={entry.exit_code}", flush=True)
            result = self.result("update_failed", entry.exit_code)
            self.awaiting_resume = True
            write_output(self.options.legacy_result_file, json.dumps(result))

    async def serve_control(self, reader, writer):
        envelope = session.Envelope.FromString(await read_record(reader, RECORD_LIMIT))
        if (
            envelope.protocol_version != PROTOCOL_VERSION
            or envelope.sequence == 0
            or envelope.session_id
            or envelope.channel_id
            or not envelope.HasField("hello")
            or envelope.hello.device_id != self.device_id
            or not envelope.hello.capabilities.agent_update
        ):
            raise ValueError("Unexpected Agent update control hello")
        version = envelope.hello.agent_version
        if version not in (self.options.from_version, self.options.to_version):
            raise ValueError("Agent connected with an unexpected version")
        if version == self.options.to_version and not self.download_verified:
            raise ValueError("Target Agent connected before package verification")
        self.connected_version = version
        print(f"Authenticated test Agent {version}", flush=True)
        received = envelope.sequence
        outgoing = 0
        # Resumption is only allowed on a new control connection, after the
        # installer test has stopped the old service and prepared its repair.
        may_resume = self.awaiting_resume and self.options.resume_file.is_file()

        async def send(body, value):
            nonlocal outgoing
            outgoing += 1
            message = session.Envelope(protocol_version=PROTOCOL_VERSION, sequence=outgoing)
            getattr(message, body).CopyFrom(value)
            await write_message(writer, message)

        await send("welcome", control.Welcome(heartbeat_seconds=2, agent_logs=self.attempts < 2 and not may_resume))
        while not self.finished.is_set():
            if version == self.options.from_version and (
                (self.attempts == 0 and self.options.start_file.is_file())
                or (self.attempts == 1 and may_resume)
            ):
                self.attempts += 1
                self.awaiting_resume = False
                self.download_verified = False
                if self.options.expected_failure_code is None or self.attempts == 2:
                    self.update.operation_id = secrets.token_hex(32)
                await send("agent_update", self.update)
                print(f"Dispatched test upgrade {self.attempts} to {self.options.to_version}", flush=True)
            message = session.Envelope.FromString(await read_record(reader, RECORD_LIMIT))
            if (
                message.protocol_version != PROTOCOL_VERSION
                or message.sequence <= received
                or message.session_id
                or message.channel_id
            ):
                raise ValueError("Invalid control sequence or scope")
            received = message.sequence
            if message.HasField("heartbeat"):
                await send("heartbeat", message.heartbeat)
            elif message.HasField("agent_logs") and message.agent_logs.entries:
                entries = message.agent_logs.entries
                await send("agent_log_ack", logs.AgentLogAck(sequence=entries[-1].sequence))
                for entry in entries:
                    self.handle_baseline_log(entry, version)
            elif message.HasField("agent_update_result"):
                result = message.agent_update_result
                if not result.operation_id or result.operation_id != self.update.operation_id:
                    raise ValueError("Agent replied to a different upgrade")
                name = update.AgentUpdateResult.Status.Name(result.status)
                print(f"{version} UPDATE_{name} exit_code={result.exit_code}", flush=True)
                if result.status == update.AgentUpdateResult.STARTED:
                    if version != self.options.from_version or result.exit_code:
                        raise ValueError("Unexpected upgrade launch result")
                    continue
                if result.status not in (
                    update.AgentUpdateResult.COMPLETED,
                    update.AgentUpdateResult.FAILED,
                    update.AgentUpdateResult.BUSY,
                ):
                    raise ValueError("Invalid upgrade outcome")
                await send("agent_update_ack", update.AgentUpdateAck(operation_id=result.operation_id))
                if result.status != update.AgentUpdateResult.COMPLETED:
                    self.finish("update_failed", result.exit_code)
                elif self.download_verified and version == self.options.to_version and result.exit_code in (0, 3010):
                    self.finish("updated", result.exit_code)
                else:
                    raise ValueError("Unexpected upgrade completion")
            else:
                raise ValueError("Unexpected message on update-only control fixture")

    async def serve_update(self, reader, writer):
        if self.attempts == 0 or self.awaiting_resume or self.downloading or self.download_verified:
            raise ValueError("Unexpected update download connection")
        self.downloading = True
        try:
            request = update.AgentUpdate.FromString(await read_record(reader, 1024))
            if request != self.update:
                raise ValueError("Agent did not request the offered package")
            for offset in range(0, len(self.package), CHUNK_SIZE):
                chunk = update.AgentUpdateChunk(offset=offset, data=self.package[offset : offset + CHUNK_SIZE])
                await write_message(writer, chunk)
            if await read_record(reader, 1024) != b"verified":
                raise ValueError("Agent sent an invalid package acknowledgment")
            self.download_verified = True
            print(f"Agent verified the installer package on attempt {self.attempts}", flush=True)
        finally:
            self.downloading = False

    async def handle_connection(self, reader, writer):
        try:
            tls = writer.get_extra_info("ssl_object")
            if tls.selected_alpn_protocol() != "ultraterimal/1":
                raise ValueError("Native TLS ALPN did not match")
            request = control.NativeConnect.FromString(await read_record(reader, 4096))
            accepted = control.NativeAccepted(protocol_version=PROTOCOL_VERSION)
            if request.protocol_version != PROTOCOL_VERSION:
                await write_message(writer, accepted)
                return
            if request.purpose == control.NativeConnect.ENROLLMENT:
                if (
                    not self.enrolled
                    and not request.credential
                    and bool(request.device_name)
                    and hmac.compare_digest(request.enrollment_code, self.enrollment_code)
                ):
                    accepted.accepted = True
                    accepted.device_id = self.device_id
                    accepted.credential = self.credential
                    self.enrolled = True
                await write_message(writer, accepted)
                return
            if (
                self.enrolled
                and request.purpose in (control.NativeConnect.CONTROL, control.NativeConnect.AGENT_UPDATE)
                and not request.enrollment_code
                and not request.device_name
                and hmac.compare_digest(request.credential, self.credential)
            ):
                accepted.accepted = True
                accepted.device_id = self.device_id
            await write_message(writer, accepted)
            if not accepted.accepted:
                return
            if request.purpose == control.NativeConnect.CONTROL:
                await self.serve_control(reader, writer)
            else:
                await self.serve_update(reader, writer)
        except (asyncio.IncompleteReadError, ConnectionError, ssl.SSLError):
            # Installation stops the old service mid-exchange. The new service must
            # still reconnect and report completion before the test can pass.
            pass
        except DecodeError:
            self.finish("fixture_error", reason="Malformed protobuf fixture message")
        except ValueError as error:
            self.finish("fixture_error", reason=str(error))
        finally:
            writer.close()
            try:
                await asyncio.wait_for(writer.wait_closed(), timeout=5)
            except (TimeoutError, ConnectionError, ssl.SSLError):
                pass


async def main(options):
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.minimum_version = ssl.TLSVersion.TLSv1_2
    tls.set_alpn_protocols(["ultraterimal/1"])
    tls.load_cert_chain(options.ca_file, options.key_file)
    gateway = UpdateGateway(options)
    listener = await asyncio.start_server(gateway.handle_connection, "127.0.0.1", 0, ssl=tls)
    async with listener:
        write_output(options.port_file, str(listener.sockets[0].getsockname()[1]))
        try:
            await asyncio.wait_for(gateway.finished.wait(), timeout=480)
        except TimeoutError:
            gateway.finish("fixture_timeout", reason="No terminal upgrade event before deadline")
    return 0 if gateway.succeeded else 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in (
        "port-file",
        "package",
        "enrollment-code-file",
        "ca-file",
        "key-file",
        "start-file",
        "legacy-result-file",
        "resume-file",
        "result-file",
    ):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--from-version", required=True)
    parser.add_argument("--to-version", required=True)
    parser.add_argument("--expected-failure-code", type=int)
    raise SystemExit(asyncio.run(main(parser.parse_args())))
