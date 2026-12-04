"""Registro de modelos del motor propio (.models/engine-models.json).

NOTA DEL OPERADOR: este es el paso que nos separa de Ollama. Los pesos que
Ollama descargó ya son un archivo GGUF dentro de su almacén; los copiamos a
.models/gguf verificando su SHA-256 y los anotamos en el registro. Desde ahí el
motor C++ los abre directamente y Ollama ya no hace falta para ese modelo.

Uso:
  python tools/engine_models.py export qwen2.5:1.5b --alias thorn:bastion9
  python tools/engine_models.py register thorn-interaccion:v4-q8 thorn-interaccion-lora-v4-fusionado/modelo-q8_0.gguf
  python tools/engine_models.py list
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MODELS = ROOT / ".models"
REGISTRY = MODELS / "engine-models.json"
NAME = re.compile(r"[A-Za-z0-9_.:/-]{1,120}")
GGUF_MAGIC = b"GGUF"


def ollama_root() -> Path:
    custom = os.environ.get("OLLAMA_MODELS")
    return Path(custom) if custom else Path.home() / ".ollama" / "models"


def manifest_path(name: str) -> Path:
    """qwen2.5:1.5b -> manifests/registry.ollama.ai/library/qwen2.5/1.5b"""
    model, _, tag = name.partition(":")
    parts = model.split("/")
    if len(parts) == 1:
        parts = ["library", *parts]
    if not NAME.fullmatch(name) or any(part in {"", ".", ".."} for part in [*parts, tag or "latest"]):
        raise ValueError(f"Nombre de modelo inválido: {name}")
    return ollama_root() / "manifests" / "registry.ollama.ai" / Path(*parts) / (tag or "latest")


def safe_relative(path: str) -> bool:
    candidate = Path(path)
    return (not candidate.is_absolute() and not candidate.drive and path.strip()
            and all(part not in {"", ".", ".."} for part in candidate.parts))


def read_registry() -> dict[str, str]:
    if not REGISTRY.is_file():
        return {}
    data = json.loads(REGISTRY.read_text(encoding="utf-8"))
    return {item["name"]: item["path"] for item in data.get("models", [])}


def write_registry(entries: dict[str, str]) -> None:
    MODELS.mkdir(exist_ok=True)
    data = {"models": [{"name": name, "path": path} for name, path in sorted(entries.items())]}
    temporary = REGISTRY.with_suffix(".tmp")
    temporary.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(REGISTRY)


def copy_verified(source: Path, destination: Path, digest: str) -> None:
    """Copia por bloques y compara el SHA-256 con el que declara el manifiesto de Ollama."""
    hasher = hashlib.sha256()
    partial = destination.with_suffix(".parcial")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with source.open("rb") as reader, partial.open("wb") as writer:
        while block := reader.read(8 * 1024 * 1024):
            hasher.update(block)
            writer.write(block)
    if hasher.hexdigest() != digest:
        partial.unlink(missing_ok=True)
        raise RuntimeError("El archivo copiado no coincide con el hash del manifiesto.")
    partial.replace(destination)


def export(name: str, aliases: list[str]) -> None:
    manifest = json.loads(manifest_path(name).read_text(encoding="utf-8"))
    layers = [layer for layer in manifest.get("layers", [])
              if layer.get("mediaType") == "application/vnd.ollama.image.model"]
    if len(layers) != 1 or not re.fullmatch(r"sha256:[0-9a-f]{64}", layers[0].get("digest", "")):
        raise RuntimeError("El manifiesto no tiene exactamente una capa de pesos válida.")
    digest = layers[0]["digest"].split(":", 1)[1]
    blob = ollama_root() / "blobs" / f"sha256-{digest}"
    with blob.open("rb") as reader:
        if reader.read(4) != GGUF_MAGIC:
            raise RuntimeError("La capa de pesos no es un archivo GGUF.")
    relative = f"gguf/{re.sub(r'[^A-Za-z0-9_.-]', '-', name)}.gguf"
    destination = MODELS / relative
    if destination.is_file() and destination.stat().st_size == blob.stat().st_size:
        print(f"{relative} ya existe; se verifica el hash.")
        hasher = hashlib.sha256()
        with destination.open("rb") as reader:
            while block := reader.read(8 * 1024 * 1024):
                hasher.update(block)
        if hasher.hexdigest() != digest:
            raise RuntimeError(f"{relative} existe pero no coincide con Ollama. Bórralo y repite.")
    else:
        print(f"Copiando {blob.stat().st_size / 1e9:.2f} GB a .models/{relative} …")
        copy_verified(blob, destination, digest)
    entries = read_registry()
    for alias in [name, *aliases]:
        if not NAME.fullmatch(alias):
            raise ValueError(f"Alias inválido: {alias}")
        entries[alias] = relative
    write_registry(entries)
    print(f"Registrado: {', '.join([name, *aliases])} -> .models/{relative}")


def register(name: str, path: str) -> None:
    if not NAME.fullmatch(name):
        raise ValueError(f"Nombre inválido: {name}")
    if not safe_relative(path):
        raise ValueError("La ruta debe ser relativa a .models y sin «..».")
    target = MODELS / path
    with target.open("rb") as reader:
        if reader.read(4) != GGUF_MAGIC:
            raise RuntimeError(f"{path} no es un archivo GGUF.")
    entries = read_registry()
    entries[name] = Path(path).as_posix()
    write_registry(entries)
    print(f"Registrado: {name} -> .models/{Path(path).as_posix()}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Modelos del motor propio de T.H.O.R.N.")
    commands = parser.add_subparsers(dest="command", required=True)
    exporting = commands.add_parser("export", help="copiar un modelo desde el almacén de Ollama")
    exporting.add_argument("name")
    exporting.add_argument("--alias", action="append", default=[])
    registering = commands.add_parser("register", help="anotar un GGUF que ya está en .models")
    registering.add_argument("name")
    registering.add_argument("path")
    commands.add_parser("list", help="mostrar el registro")
    args = parser.parse_args()
    try:
        if args.command == "export":
            export(args.name, args.alias)
        elif args.command == "register":
            register(args.name, args.path)
        else:
            for name, path in sorted(read_registry().items()):
                exists = "ok" if (MODELS / path).is_file() else "FALTA"
                print(f"{name:32} {path:60} {exists}")
    except (OSError, ValueError, RuntimeError, json.JSONDecodeError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
