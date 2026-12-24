"""Manual TLS/systemd upgrade checks on a disposable Linux host without an installed Agent."""

import argparse
import asyncio
import json
import os
from pathlib import Path
import secrets
import shutil
import ssl
import subprocess
import tempfile
from types import SimpleNamespace

from update_gateway import UpdateGateway, read_record, update, write_message


UNIT = "ultraterimal-agent.service"


def run(*args, check=True):
    return subprocess.run(args, check=check, capture_output=True, text=True, timeout=30).stdout.strip()


def prop(name):
    return run("systemctl", "show", UNIT, "--property=" + name, "--value", check=False)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class LinuxGateway(UpdateGateway):
    def __init__(self, options, scenario):
        super().__init__(options)
        self.scenario = scenario
        self.control = None
        self.cancelled = asyncio.Event()
        if scenario == "bad_digest":
            self.package = bytes([self.package[0] ^ 1]) + self.package[1:]

    async def serve_control(self, reader, writer):
        self.control = writer
        await super().serve_control(reader, writer)

    async def serve_update(self, reader, writer):
        if self.scenario != "disconnect":
            return await super().serve_update(reader, writer)
        request = update.AgentUpdate.FromString(await read_record(reader, 1024))
        if request != self.update:
            raise ValueError("Unexpected download descriptor")
        await write_message(writer, update.AgentUpdateChunk(offset=0, data=self.package[:1]))
        self.control.close()
        # No more data: only the control disconnect can interrupt this download.
        if not await reader.read(1):
            self.cancelled.set()


async def exercise(root, baseline, candidate, tls, scenario):
    require(prop("LoadState") == "not-found", "Refusing to use an existing Agent unit")
    work = root / scenario
    work.mkdir()
    agent = work / "agent"
    shutil.copy2(baseline, agent)
    entry = work / "entry"
    entry.symlink_to(agent)
    code = work / "code"
    code.write_text(secrets.token_hex(32))
    package = candidate
    if scenario == "restart_failed":
        package = work / "invalid-image"
        package.write_bytes(b"not a Linux executable")
    options = SimpleNamespace(
        package=package, enrollment_code_file=code, from_version=run(baseline, "--version"),
        to_version=run(candidate, "--version"), start_file=work / "start", result_file=work / "result.json",
        expected_failure_code=None,
    )
    gateway = LinuxGateway(options, scenario)
    listener = await asyncio.start_server(gateway.handle_connection, "127.0.0.1", 0, ssl=tls)
    async with listener:
        credential = work / "credential"
        config = dict(host="localhost", address="127.0.0.1", port=str(listener.sockets[0].getsockname()[1]),
                      ca_file=str(root / "ca.pem"), credential_file=str(credential))
        bootstrap = work / "bootstrap.json"
        bootstrap.write_text(json.dumps(config))
        enrollment = await asyncio.create_subprocess_exec(agent, "--enroll", bootstrap, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
        encoded, _ = await asyncio.wait_for(enrollment.communicate(json.dumps(dict(code=code.read_text(), name="linux-upgrade-test")).encode()), 20)
        require(enrollment.returncode == 0 and json.loads(encoded)["device_id"] == gateway.device_id, "Enrollment failed")
        (work / "agent.json").write_bytes(encoded)
        try:
            run("systemd-run", "--quiet", "--unit=" + UNIT, "--property=Type=notify", "--property=RuntimeMaxSec=90s",
                "--property=TimeoutStartSec=10s", "--property=TimeoutStopSec=10s", "--", entry, "--service")
            before = prop("MainPID")
            require(before.isdecimal() and os.path.samefile(f"/proc/{before}/exe", agent), "Unexpected baseline service")
            if scenario == "wrong_image":
                # systemctl restart will succeed but run a different copy of the old binary.
                shutil.copy2(agent, work / "other")
                entry.unlink()
                entry.symlink_to(work / "other")
            options.start_file.touch()
            await asyncio.wait_for(gateway.finished.wait(), 45)
            if scenario == "disconnect":
                await asyncio.wait_for(gateway.cancelled.wait(), 5)
            result = json.loads(options.result_file.read_text())
            success = scenario == "success"
            expected_exit = 0 if success else 13 if scenario in ("bad_digest", "disconnect") else 1
            require(result["status"] == ("updated" if success else "update_failed") and result["exit_code"] == expected_exit, f"{scenario}: {result}")
            require(result["download_verified"] == (scenario not in ("bad_digest", "disconnect")), "Unverified package acknowledged")
            require(result["version"] == (options.to_version if success else options.from_version), "Receipt from wrong service version")
            after = prop("MainPID")
            require(prop("ActiveState") == "active" and after.isdecimal(), "Service not restored")
            require((before == after) == (scenario in ("bad_digest", "disconnect")), "Unexpected service restart behavior")
            expected = candidate if success else baseline
            require(agent.read_bytes() == expected.read_bytes() and Path(f"/proc/{after}/exe").read_bytes() == expected.read_bytes(), "Disk and running image differ")
            require(credential.read_bytes() == gateway.credential and gateway.attempts == 1, "Identity or operation changed")
            journal = work / ".update"
            async with asyncio.timeout(5):
                while (journal / "operation").exists() or list(journal.glob("result-*")):
                    await asyncio.sleep(0.05)
            require(not list(journal.glob(".utpart.*")), "Download left a partial file")
            print(f"PASS {scenario}: {result['version']} exit_code={expected_exit}, ACK retired", flush=True)
        finally:
            if str(work) in prop("ExecStart"):
                run("systemctl", "stop", UNIT)
                if prop("ActiveState") == "failed":
                    run("systemctl", "reset-failed", UNIT)


async def main(args):
    require(os.geteuid() == 0 and args.disposable_system, "Requires explicit --disposable-system and root")
    require(not os.path.lexists("/etc/ultraterimal/agent.json") and not os.path.lexists("/opt/ultraterimal/agent"), "Existing Agent installation")
    with tempfile.TemporaryDirectory(prefix="ut-linux-upgrade-") as directory:
        root = Path(directory)
        run("openssl", "req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-subj", "/CN=localhost",
            "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "extendedKeyUsage=serverAuth", "-keyout", root / "key.pem", "-out", root / "ca.pem")
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.set_alpn_protocols(["ultraterimal/1"])
        tls.load_cert_chain(root / "ca.pem", root / "key.pem")
        for scenario in ("bad_digest", "disconnect", "restart_failed", "wrong_image", "success"):
            await exercise(root, args.baseline.resolve(), args.candidate.resolve(), tls, scenario)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disposable-system", action="store_true", required=True)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    asyncio.run(main(parser.parse_args()))
