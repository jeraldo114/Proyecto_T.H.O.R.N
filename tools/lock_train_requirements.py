"""Regenera requirements-train.txt con hashes sin descargar las ruedas de PyTorch.

NOTA DEL OPERADOR: pip-compile, con el índice de PyTorch, termina bajando ruedas
de torch de ~2,6 GB solo para calcular hashes. Aquí pip resuelve las versiones
leyendo únicamente metadatos (pip install --dry-run --report) y los hashes se
toman de los propios índices, que los publican junto a cada archivo. El
resultado es el mismo formato que instala `pip install --require-hashes`.

Uso: python tools/lock_train_requirements.py
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from html.parser import HTMLParser
from pathlib import Path

import httpx

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "requirements-train.in"
TARGET = ROOT / "requirements-train.txt"
PYTORCH = "https://download.pytorch.org/whl/cu126"
PYPI = "https://pypi.org/simple"


def canonical(name: str) -> str:
    return re.sub(r"[-_.]+", "-", name).lower()


class Links(HTMLParser):
    """Enlaces de un índice simple (PEP 503) con su sha256 en el fragmento."""

    def __init__(self) -> None:
        super().__init__()
        self.files: dict[str, str] = {}

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        href = dict(attrs).get("href") or ""
        if tag == "a" and "#sha256=" in href:
            url, digest = href.split("#sha256=", 1)
            self.files[httpx.URL(url).path.rsplit("/", 1)[-1].replace("%2B", "+")] = digest


def resolve(pins: list[str]) -> list[dict[str, object]]:
    """Resolución de pip para esta plataforma, solo con metadatos (PEP 658)."""
    with tempfile.TemporaryDirectory() as folder:
        requirements, report = Path(folder) / "pines.txt", Path(folder) / "report.json"
        requirements.write_text("\n".join(pins) + "\n", encoding="utf-8")
        subprocess.run([sys.executable, "-m", "pip", "install", "--dry-run", "--ignore-installed", "--quiet",
                        "--no-cache-dir", "--only-binary=:all:", "--report", str(report),
                        "--index-url", PYTORCH, "--extra-index-url", PYPI, "-r", str(requirements)], check=True)
        return json.loads(report.read_text(encoding="utf-8"))["install"]


def hashes(client: httpx.Client, name: str, version: str) -> list[str]:
    """Todos los archivos de esa versión en ambos índices, como hace pip-compile."""
    found: set[str] = set()
    prefix = f"{canonical(name).replace('-', '_')}-{version}"
    for index in (PYTORCH, PYPI):
        response = client.get(f"{index}/{canonical(name)}/")
        # El índice de PyTorch responde 403 (no 404) para paquetes que no aloja.
        if response.status_code in {403, 404}:
            continue
        response.raise_for_status()
        parser = Links()
        parser.feed(response.text)
        for filename, digest in parser.files.items():
            normalized = canonical(filename.split("-", 1)[0]).replace("-", "_") + "-" + filename.split("-", 1)[1]
            if normalized.startswith(prefix + "-") or normalized.startswith(prefix + ".tar") or normalized == prefix + ".zip":
                found.add(digest)
    if not found:
        raise RuntimeError(f"Sin hashes publicados para {name}=={version}")
    return sorted(found)


def main() -> int:
    pins = [line.strip() for line in SOURCE.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")]
    direct = {canonical(re.split(r"[=<>!~\[ ]", pin, maxsplit=1)[0]) for pin in pins}
    installs = resolve(pins)
    lines = [
        "#",
        "# Generado por tools/lock_train_requirements.py con Python 3.12 en Windows,",
        "# a partir de requirements-train.in (resolución por metadatos, hashes de los índices).",
        "# Instalar con:",
        f"#    pip install --require-hashes -r requirements-train.txt --index-url {PYTORCH} --extra-index-url {PYPI}",
        "#",
    ]
    with httpx.Client(trust_env=False, timeout=60, follow_redirects=True,
                      headers={"Accept": "text/html"}) as client:
        for item in sorted(installs, key=lambda entry: canonical(entry["metadata"]["name"])):
            name, version = item["metadata"]["name"], item["metadata"]["version"]
            digests = hashes(client, name, version)
            lines.append(f"{canonical(name)}=={version} \\")
            lines += [f"    --hash=sha256:{digest}" + (" \\" if index < len(digests) - 1 else "")
                      for index, digest in enumerate(digests)]
            if canonical(name) in direct:
                lines.append("    # via -r requirements-train.in")
    TARGET.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"{TARGET.name}: {len(installs)} paquetes fijados con hashes.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
