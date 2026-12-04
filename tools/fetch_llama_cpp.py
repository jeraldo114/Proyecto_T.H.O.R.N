"""Descarga llama.cpp en la versión fijada para el motor C++ y comprueba el commit exacto.

NOTA DEL OPERADOR: llama.cpp es la biblioteca que hace la matemática del modelo
(carga el GGUF y genera tokens). Ollama la lleva por dentro; nuestro motor la
compila directamente. La fijamos a la misma versión del conversor GGUF (b12048)
para que el archivo convertido y el código que lo lee coincidan.

Uso: python tools/fetch_llama_cpp.py   (idempotente; no toca nada si ya está)
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DESTINATION = ROOT / "engine" / "third_party" / "llama.cpp"
REPOSITORY = "https://github.com/ggml-org/llama.cpp.git"
TAG = "b12048"
COMMIT = "2c93f0b6e1f8417d898e21a729ba324032ed16d4"


def git(*args: str, cwd: Path | None = None) -> str:
    result = subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True)
    return result.stdout.strip()


def current_commit() -> str | None:
    if not (DESTINATION / ".git").exists():
        return None
    try:
        return git("rev-parse", "HEAD", cwd=DESTINATION)
    except subprocess.CalledProcessError:
        return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.parse_args()
    found = current_commit()
    if found == COMMIT:
        print(f"llama.cpp {TAG} ya está en {DESTINATION.relative_to(ROOT)}")
        return 0
    if found is not None or (DESTINATION.exists() and any(DESTINATION.iterdir())):
        print(f"{DESTINATION} existe con otro contenido ({found or 'sin git'}). Bórrala a mano para volver a descargar.",
              file=sys.stderr)
        return 1
    DESTINATION.parent.mkdir(parents=True, exist_ok=True)
    git("clone", "--depth", "1", "--branch", TAG, "--single-branch", REPOSITORY, str(DESTINATION))
    found = current_commit()
    if found != COMMIT:
        # Una etiqueta movida no debe colarse en silencio: el motor solo se probó con este commit.
        print(f"La etiqueta {TAG} apunta a {found}, se esperaba {COMMIT}. No compiles este código.", file=sys.stderr)
        return 1
    print(f"llama.cpp {TAG} ({COMMIT[:12]}) descargado en {DESTINATION.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
