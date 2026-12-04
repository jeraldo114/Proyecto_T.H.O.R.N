"""Motor propio (thorn-engine): elección del motor, token, arranque y registro de modelos.

La prueba de integración real (carga un GGUF y genera con gramática) solo corre con
THORN_ENGINE_INTEGRATION=1 y el motor compilado: tarda unos segundos y usa ~1 GB de RAM.
"""

from __future__ import annotations

import asyncio
import contextlib
import hashlib
import io
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import AsyncMock, patch

import httpx

from core.brain.brain_host import EngineHost, LocalBrainHost, engine_executable
from core.brain.local_llm import LocalLanguageModel
from tools import engine_models


class SilentAudit:
    enabled = True

    async def append(self, *args: object, **kwargs: object) -> int:
        return 1


class EngineSelectionTests(unittest.IsolatedAsyncioTestCase):
    async def test_thorn_engine_sends_its_token_on_every_request(self) -> None:
        seen: list[str | None] = []

        def handler(request: httpx.Request) -> httpx.Response:
            seen.append(request.headers.get("Authorization"))
            return httpx.Response(200, json={"models": [{"name": "thorn:bastion9"}]})

        with patch.dict(os.environ, {"THORN_BRAIN_ENGINE": "thorn", "THORN_ENGINE_TOKEN": "t" * 24}):
            model = LocalLanguageModel(SilentAudit(), endpoint="http://127.0.0.1:11435", model="thorn:bastion9",
                                       transport=httpx.MockTransport(handler))
        self.addAsyncCleanup(model.stop)
        self.assertIsInstance(model.host, EngineHost)
        self.assertEqual(model.host.endpoint, "http://127.0.0.1:11435")
        status = await model.probe()
        self.assertEqual(status["state"], "ready")
        self.assertEqual(seen, ["Bearer " + "t" * 24])

    async def test_ollama_stays_the_default_and_sends_no_token(self) -> None:
        with patch.dict(os.environ, {}, clear=False):
            os.environ.pop("THORN_BRAIN_ENGINE", None)
            model = LocalLanguageModel(SilentAudit(), endpoint="http://127.0.0.1:11434", model="test:local")
        self.addAsyncCleanup(model.stop)
        self.assertIsInstance(model.host, LocalBrainHost)
        self.assertNotIn("authorization", model.client.headers)

    def test_unknown_engine_is_rejected(self) -> None:
        with patch.dict(os.environ, {"THORN_BRAIN_ENGINE": "nube"}), self.assertRaises(ValueError):
            LocalLanguageModel(SilentAudit(), endpoint="http://127.0.0.1:11435", model="thorn:bastion9")

    async def test_autostart_uses_the_engine_host_on_its_own_port(self) -> None:
        def offline(request: httpx.Request) -> httpx.Response:
            raise httpx.ConnectError("offline", request=request)

        with patch.dict(os.environ, {"THORN_BRAIN_ENGINE": "thorn", "THORN_BRAIN_AUTOSTART": "1"}):
            model = LocalLanguageModel(SilentAudit(), endpoint="http://127.0.0.1:11435", model="thorn:bastion9",
                                       transport=httpx.MockTransport(offline))
            self.addAsyncCleanup(model.stop)
            with patch.object(model.host, "start", new=AsyncMock(return_value=False)) as start:
                await model.start()
        start.assert_awaited_once()
        self.assertEqual(model.state, "engine_unavailable")


class EngineHostTests(unittest.IsolatedAsyncioTestCase):
    def test_token_travels_by_environment_never_by_argument(self) -> None:
        with patch.dict(os.environ, {"THORN_ENGINE_THREADS": "6", "THORN_ENGINE_GPU_LAYERS": "-1"}):
            os.environ.pop("THORN_ENGINE_TOKEN", None)
            host = EngineHost(executable=Path("motor"), registry=Path("models.json"))
            arguments = host.arguments()
        self.assertGreaterEqual(len(host.token), 32)
        self.assertNotIn(host.token, " ".join(arguments))
        self.assertIn("--watch-stdin", arguments)  # el motor se apaga si muere el proceso de Thorn
        self.assertEqual(arguments[arguments.index("--threads") + 1], "6")
        self.assertEqual(arguments[arguments.index("--gpu-layers") + 1], "-1")
        self.assertEqual(EngineHost().token != EngineHost().token, "THORN_ENGINE_TOKEN" not in os.environ)

    async def test_only_our_engine_counts_as_ready(self) -> None:
        def answer(version: object, status: int = 200) -> httpx.MockTransport:
            return httpx.MockTransport(lambda request: httpx.Response(status, json={"version": version}))

        # Ollama en el mismo puerto responde 200 aunque ignore el token: no es nuestro motor.
        self.assertFalse(await EngineHost(transport=answer("0.40.7")).ready())
        self.assertFalse(await EngineHost(transport=answer("thorn-engine 0.1.0", 401)).ready())
        self.assertTrue(await EngineHost(transport=answer("thorn-engine 0.1.0")).ready())

    def test_engine_log_is_rotated_instead_of_growing_forever(self) -> None:
        from core.brain import brain_host
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / "logs" / "thorn-engine.log"
            log.parent.mkdir()
            log.write_bytes(b"x" * (brain_host.ENGINE_LOG_LIMIT + 1))
            with patch.object(brain_host, "ENGINE_LOG", log):
                handle = EngineHost.open_log()
                handle.close()
            self.assertEqual(log.stat().st_size, 0)
            self.assertEqual((log.parent / "thorn-engine.log.1").stat().st_size, brain_host.ENGINE_LOG_LIMIT + 1)

    async def test_missing_binary_or_registry_does_not_launch_anything(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            host = EngineHost(port=11499, executable=Path(folder) / "no-existe", registry=Path(folder) / "models.json")
            with patch("asyncio.create_subprocess_exec", new=AsyncMock()) as launch:
                self.assertFalse(await host.start())
            launch.assert_not_awaited()


class ModelRegistryToolTests(unittest.TestCase):
    def setUp(self) -> None:
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        root = Path(self.folder.name)
        self.ollama, self.models = root / "ollama", root / "models"
        for name, value in {"MODELS": self.models, "REGISTRY": self.models / "engine-models.json"}.items():
            patcher = patch.object(engine_models, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        environment = patch.dict(os.environ, {"OLLAMA_MODELS": str(self.ollama)})
        environment.start()
        self.addCleanup(environment.stop)
        self.enterContext(contextlib.redirect_stdout(io.StringIO()))  # la herramienta informa por consola

    def fake_ollama_model(self, name: str, payload: bytes, digest: str | None = None) -> None:
        digest = digest or hashlib.sha256(payload).hexdigest()
        (self.ollama / "blobs").mkdir(parents=True, exist_ok=True)
        (self.ollama / "blobs" / f"sha256-{hashlib.sha256(payload).hexdigest()}").write_bytes(payload)
        manifest = engine_models.manifest_path(name)
        manifest.parent.mkdir(parents=True, exist_ok=True)
        manifest.write_text(json.dumps({"layers": [
            {"mediaType": "application/vnd.ollama.image.model", "digest": f"sha256:{digest}"}]}), encoding="utf-8")

    def test_manifest_paths_follow_ollama_layout(self) -> None:
        self.assertEqual(engine_models.manifest_path("qwen2.5:1.5b").relative_to(self.ollama).parts,
                         ("manifests", "registry.ollama.ai", "library", "qwen2.5", "1.5b"))
        self.assertEqual(engine_models.manifest_path("usuario/modelo").parts[-3:], ("usuario", "modelo", "latest"))
        for bad in ("../../x", "a b", "modelo:.."):
            with self.assertRaises(ValueError):
                engine_models.manifest_path(bad)

    def test_export_copies_verified_weights_and_registers_aliases(self) -> None:
        payload = b"GGUF" + os.urandom(4096)
        self.fake_ollama_model("qwen2.5:1.5b", payload)
        engine_models.export("qwen2.5:1.5b", ["thorn:bastion9"])
        copied = self.models / "gguf" / "qwen2.5-1.5b.gguf"
        self.assertEqual(copied.read_bytes(), payload)
        self.assertEqual(engine_models.read_registry(),
                         {"qwen2.5:1.5b": "gguf/qwen2.5-1.5b.gguf", "thorn:bastion9": "gguf/qwen2.5-1.5b.gguf"})

    def test_export_refuses_corrupted_or_non_gguf_weights(self) -> None:
        self.fake_ollama_model("roto:1", b"GGUF datos", digest="0" * 64)
        with self.assertRaises(OSError):  # el blob con ese hash no existe
            engine_models.export("roto:1", [])
        # Blob presente pero alterado: el hash de la copia no coincide y no queda nada a medias.
        tampered = b"GGUF original"
        self.fake_ollama_model("alterado:1", tampered)
        blob = self.ollama / "blobs" / f"sha256-{hashlib.sha256(tampered).hexdigest()}"
        blob.write_bytes(b"GGUF alterado")
        with self.assertRaises(RuntimeError):
            engine_models.export("alterado:1", [])
        self.assertFalse(list(self.models.rglob("*.parcial")))
        self.fake_ollama_model("texto:1", b"no es un modelo")
        with self.assertRaises(RuntimeError):
            engine_models.export("texto:1", [])
        self.assertFalse((self.models / "gguf").exists() and any((self.models / "gguf").iterdir()))

    def test_register_only_accepts_relative_gguf_paths(self) -> None:
        (self.models / "propio").mkdir(parents=True)
        (self.models / "propio" / "m.gguf").write_bytes(b"GGUF")
        engine_models.register("thorn-interaccion:v4-q8", "propio/m.gguf")
        self.assertEqual(engine_models.read_registry(), {"thorn-interaccion:v4-q8": "propio/m.gguf"})
        for bad in ("../fuera.gguf", "/etc/m.gguf", "C:/m.gguf"):
            with self.assertRaises((ValueError, OSError)):
                engine_models.register("x", bad)


class BuildScriptTests(unittest.TestCase):
    def test_every_build_sets_both_gpu_backends_explicitly(self) -> None:
        from tools import build_engine
        for flags in build_engine.GPU_FLAGS.values():
            self.assertEqual({flag.split("=")[0] for flag in flags}, {"-DGGML_VULKAN", "-DGGML_CUDA"})

    def test_vulkan_sdk_is_found_from_the_environment(self) -> None:
        from tools import build_engine
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / "Include" / "vulkan").mkdir(parents=True)
            (Path(folder) / "Include" / "vulkan" / "vulkan.h").write_text("", encoding="utf-8")
            with patch.dict(os.environ, {"VULKAN_SDK": folder}):
                self.assertEqual(build_engine.vulkan_sdk(), Path(folder))


@unittest.skipUnless(os.environ.get("THORN_ENGINE_INTEGRATION") == "1" and engine_executable().is_file()
                     and (Path(__file__).resolve().parents[1] / ".models" / "engine-models.json").is_file(),
                     "Integración real: THORN_ENGINE_INTEGRATION=1, motor compilado y modelos registrados.")
class EngineIntegrationTests(unittest.IsolatedAsyncioTestCase):
    async def test_real_engine_answers_valid_json_with_grammar(self) -> None:
        registry = json.loads((Path(__file__).resolve().parents[1] / ".models" / "engine-models.json")
                              .read_text(encoding="utf-8"))
        name = min((item["name"] for item in registry["models"]), key=lambda item: "interaccion" not in item)
        host = EngineHost(port=11498)
        self.addAsyncCleanup(host.stop)
        self.assertTrue(await host.start())
        async with httpx.AsyncClient(base_url=host.endpoint, trust_env=False, headers=host.headers(),
                                     timeout=120) as client:
            self.assertEqual((await client.get("/api/tags", headers={"Authorization": "Bearer otro-token-x"}))
                             .status_code, 401)
            response = await client.post("/api/generate", json={
                "model": name, "stream": False, "prompt": "Responde con un saludo.", "keep_alive": 0,
                "format": {"type": "object", "properties": {"saludo": {"type": "string"}}, "required": ["saludo"]},
                "options": {"temperature": 0, "num_ctx": 512, "num_predict": 48}})
        response.raise_for_status()
        result = response.json()
        self.assertIsInstance(json.loads(result["response"])["saludo"], str)
        self.assertGreater(result["eval_count"], 0)

    async def test_engine_exits_when_its_parent_closes_stdin(self) -> None:
        # Simula que el proceso de Thorn murió: el sistema cierra la tubería de entrada.
        host = EngineHost(port=11497)
        self.addAsyncCleanup(host.stop)
        self.assertTrue(await host.start())
        process = host.process
        process.stdin.close()
        await asyncio.wait_for(process.wait(), timeout=5)
        self.assertFalse(await host.ready())


if __name__ == "__main__":
    unittest.main()
