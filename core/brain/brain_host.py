"""Arranque opcional del motor de lenguaje: Ollama instalado o thorn-engine propio, solo loopback."""

from __future__ import annotations

import asyncio
import os
import secrets
import subprocess
from pathlib import Path

import httpx


class LocalBrainHost:
    """Cierra solo el proceso que haya creado, nunca una instancia ajena."""

    endpoint = "http://127.0.0.1:11434"

    def __init__(self) -> None:
        self.process: asyncio.subprocess.Process | None = None

    def headers(self) -> dict[str, str]:
        return {}

    async def start(self) -> bool:
        async with httpx.AsyncClient(base_url="http://127.0.0.1:11434", trust_env=False, follow_redirects=False, timeout=1) as client:
            async def ready() -> bool:
                try:
                    response = await client.get("/api/tags")
                    return response.status_code == 200 and isinstance(response.json().get("models"), list)
                except (httpx.HTTPError, ValueError, AttributeError):
                    return False
            if await ready():
                return True
            if self.process is not None and self.process.returncode is None:
                await self.stop()
            if os.name != "nt":
                return False
            executable = Path(os.environ.get("LOCALAPPDATA", "")) / "Programs" / "Ollama" / "ollama.exe"
            if not await asyncio.to_thread(executable.is_file):
                return False
            allowed = {"SYSTEMROOT", "WINDIR", "PATH", "TEMP", "TMP", "USERPROFILE", "LOCALAPPDATA", "APPDATA", "HOMEDRIVE", "HOMEPATH"}
            environment = {key: value for key, value in os.environ.items() if key.upper() in allowed}
            environment.update({"OLLAMA_NO_CLOUD": "1", "OLLAMA_HOST": "127.0.0.1:11434",
                "OLLAMA_NUM_PARALLEL": "1", "OLLAMA_MAX_LOADED_MODELS": "1", "OLLAMA_CONTEXT_LENGTH": "2048"})
            try:
                self.process = await asyncio.create_subprocess_exec(str(executable), "serve", env=environment,
                    stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL,
                    creationflags=subprocess.CREATE_NO_WINDOW)
                async with asyncio.timeout(8):
                    while self.process.returncode is None:
                        if await ready():
                            return True
                        await asyncio.sleep(0.2)
            except asyncio.CancelledError:
                await self.stop()
                raise
            except (OSError, TimeoutError):
                pass
            await self.stop()
            return False

    async def stop(self) -> None:
        process, self.process = self.process, None
        if process is None or process.returncode is not None:
            return
        try:
            process.terminate()
        except ProcessLookupError:
            return
        try:
            async with asyncio.timeout(3):
                await process.wait()
        except TimeoutError:
            process.kill(); await process.wait()


ROOT = Path(__file__).resolve().parents[2]
ENGINE_PORT = 11435
# Lo mínimo para el sistema y la GPU: los drivers guardan su caché de shaders en estas carpetas.
_ALLOWED_ENVIRONMENT = {"SYSTEMROOT", "WINDIR", "PATH", "TEMP", "TMP", "HOME", "USERPROFILE", "LANG",
                        "LOCALAPPDATA", "APPDATA", "PROGRAMDATA", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR",
                        "VK_ICD_FILENAMES", "VK_DRIVER_FILES"}
ENGINE_LOG = ROOT / "logs" / "thorn-engine.log"
ENGINE_LOG_LIMIT = 1024 * 1024


def engine_executable() -> Path:
    return ROOT / "engine" / "build" / ("thorn-engine.exe" if os.name == "nt" else "thorn-engine")


class EngineHost:
    """Arranca thorn-engine, el motor C++ propio. Igual que con Ollama: solo cierra lo que creó.

    NOTA DEL OPERADOR: cada arranque genera un token nuevo que solo conocen este
    proceso y el motor (va por variable de entorno, no por argumento visible).
    Así otro programa de la PC no puede usar el modelo aunque conozca el puerto.
    """

    def __init__(self, *, port: int = ENGINE_PORT, executable: Path | None = None,
                 registry: Path | None = None, transport: httpx.AsyncBaseTransport | None = None) -> None:
        self.port, self.transport = port, transport
        self.endpoint = f"http://127.0.0.1:{port}"
        self.executable = executable or engine_executable()
        self.registry = registry or ROOT / ".models" / "engine-models.json"
        # Un token fijo en el entorno permite conectarse a un motor iniciado a mano.
        self.token = os.getenv("THORN_ENGINE_TOKEN") or secrets.token_urlsafe(32)
        self.process: asyncio.subprocess.Process | None = None

    def headers(self) -> dict[str, str]:
        return {"Authorization": f"Bearer {self.token}"}

    async def ready(self) -> bool:
        """Solo cuenta como listo nuestro motor con nuestro token: Ollama en el mismo puerto no sirve."""
        async with httpx.AsyncClient(base_url=self.endpoint, trust_env=False, follow_redirects=False,
                                     timeout=1, headers=self.headers(), transport=self.transport) as client:
            try:
                response = await client.get("/api/version")
                version = response.json().get("version") if response.status_code == 200 else None
                return isinstance(version, str) and version.startswith("thorn-engine ")
            except (httpx.HTTPError, ValueError, AttributeError):
                return False

    @staticmethod
    def open_log() -> object:
        """Errores del motor en logs/thorn-engine.log (sin prompts); se rota al pasar 1 MiB."""
        try:
            ENGINE_LOG.parent.mkdir(exist_ok=True)
            if ENGINE_LOG.is_file() and ENGINE_LOG.stat().st_size > ENGINE_LOG_LIMIT:
                ENGINE_LOG.replace(ENGINE_LOG.with_name(ENGINE_LOG.name + ".1"))
            return ENGINE_LOG.open("ab")
        except OSError:
            return asyncio.subprocess.DEVNULL

    def arguments(self) -> list[str]:
        # --watch-stdin: si este proceso muere, el sistema cierra la tubería y el motor se apaga solo.
        arguments = [str(self.executable), "--models", str(self.registry), "--port", str(self.port),
                     "--watch-stdin"]
        threads, layers = os.getenv("THORN_ENGINE_THREADS", ""), os.getenv("THORN_ENGINE_GPU_LAYERS", "")
        if threads.isdigit():
            arguments += ["--threads", threads]
        if layers.lstrip("-").isdigit():
            arguments += ["--gpu-layers", layers]
        return arguments

    async def start(self) -> bool:
        if await self.ready():
            return True
        if self.process is not None and self.process.returncode is None:
            await self.stop()
        if not await asyncio.to_thread(self.executable.is_file) or not await asyncio.to_thread(self.registry.is_file):
            return False
        environment = {key: value for key, value in os.environ.items() if key.upper() in _ALLOWED_ENVIRONMENT}
        environment["THORN_ENGINE_TOKEN"] = self.token
        log = await asyncio.to_thread(self.open_log)
        try:
            try:
                self.process = await asyncio.create_subprocess_exec(*self.arguments(), env=environment,
                    stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.DEVNULL, stderr=log,
                    creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
            finally:
                if log is not asyncio.subprocess.DEVNULL:
                    log.close()  # el proceso hijo ya tiene su propia copia del archivo
            async with asyncio.timeout(8):
                while self.process.returncode is None:
                    if await self.ready():
                        return True
                    await asyncio.sleep(0.2)
        except asyncio.CancelledError:
            await self.stop()
            raise
        except (OSError, TimeoutError):
            pass
        await self.stop()
        return False

    async def stop(self) -> None:
        process, self.process = self.process, None
        if process is None or process.returncode is not None:
            return
        # Cerrar la entrada le pide al motor que se apague solo y descargue el modelo.
        if process.stdin is not None:
            process.stdin.close()
            try:
                async with asyncio.timeout(3):
                    await process.wait()
                return
            except TimeoutError:
                pass
        try:
            process.terminate()
        except ProcessLookupError:
            return
        try:
            async with asyncio.timeout(3):
                await process.wait()
        except TimeoutError:
            process.kill(); await process.wait()
