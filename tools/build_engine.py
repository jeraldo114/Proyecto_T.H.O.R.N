"""Compila el motor C++ (thorn-engine) y ejecuta sus pruebas.

Windows: usa MSVC, CMake y Ninja de Visual Studio Build Tools 2022 (se cargan con vcvars64).
Fedora/Linux: usa gcc o clang y cmake del sistema (dnf install gcc-c++ cmake ninja-build).

Uso:
  python tools/build_engine.py                 # CPU, Release
  python tools/build_engine.py --gpu vulkan    # Windows: Vulkan SDK de LunarG
                                               # Fedora: sudo dnf install vulkan-headers vulkan-loader-devel glslc
  python tools/build_engine.py --gpu cuda      # requiere el CUDA Toolkit (nvcc)
  python tools/build_engine.py --sanitize      # Linux: detectores de memoria (ASan/UBSan)
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "engine"
BUILD = SOURCE / "build"
# Se fijan los dos en cada configuración: CMake recuerda el valor anterior si no se repite.
GPU_FLAGS = {"cpu": ["-DGGML_VULKAN=OFF", "-DGGML_CUDA=OFF"],
             "cuda": ["-DGGML_VULKAN=OFF", "-DGGML_CUDA=ON"],
             "vulkan": ["-DGGML_VULKAN=ON", "-DGGML_CUDA=OFF"]}


def vulkan_sdk() -> Path | None:
    """VULKAN_SDK del proceso, o el que el instalador dejó en Windows (aunque la consola sea anterior)."""
    candidates = [os.environ.get("VULKAN_SDK", "")]
    if os.name == "nt":
        import winreg
        for root, key in ((winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\Session Manager\Environment"),
                          (winreg.HKEY_CURRENT_USER, "Environment")):
            try:
                with winreg.OpenKey(root, key) as handle:
                    candidates.append(str(winreg.QueryValueEx(handle, "VULKAN_SDK")[0]))
            except OSError:
                pass
        installed = sorted(Path("C:/VulkanSDK").glob("*"), reverse=True) if Path("C:/VulkanSDK").is_dir() else []
        candidates += [str(path) for path in installed]
    for candidate in candidates:
        path = Path(candidate) if candidate else None
        if path and (path / "Include" / "vulkan" / "vulkan.h").is_file():
            return path
    return None


def vcvars() -> Path | None:
    """Encuentra vcvars64.bat con vswhere, sin suponer la edición instalada."""
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / \
        "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.is_file():
        return None
    result = subprocess.run([str(vswhere), "-latest", "-products", "*", "-requires",
                             "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
                            capture_output=True, text=True, check=False)
    path = Path(result.stdout.strip()) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    return path if result.stdout.strip() and path.is_file() else None


def commands(args: argparse.Namespace) -> list[list[str]]:
    build_type = "Debug" if args.debug or args.sanitize else "Release"
    configure = ["cmake", "-S", str(SOURCE), "-B", str(BUILD), "-G", "Ninja", f"-DCMAKE_BUILD_TYPE={build_type}",
                 *GPU_FLAGS[args.gpu]]
    if args.sanitize:
        configure += ["-DLLAMA_SANITIZE_ADDRESS=ON", "-DLLAMA_SANITIZE_UNDEFINED=ON",
                      "-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer"]
    return [configure, ["cmake", "--build", str(BUILD), "--parallel", str(args.jobs)],
            ["ctest", "--test-dir", str(BUILD), "--output-on-failure"]]


def main() -> int:
    parser = argparse.ArgumentParser(description="Compila thorn-engine y corre sus pruebas.")
    parser.add_argument("--gpu", choices=sorted(GPU_FLAGS), default="cpu")
    parser.add_argument("--debug", action="store_true")
    parser.add_argument("--sanitize", action="store_true", help="solo Linux")
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    args = parser.parse_args()
    if not (SOURCE / "third_party" / "llama.cpp" / "CMakeLists.txt").is_file():
        print("Falta llama.cpp: ejecuta primero python tools/fetch_llama_cpp.py", file=sys.stderr)
        return 1
    if args.sanitize and os.name == "nt":
        print("--sanitize solo está preparado para Linux.", file=sys.stderr)
        return 1
    steps = commands(args)
    if args.gpu == "vulkan" and os.name == "nt":
        sdk = vulkan_sdk()
        if sdk is None:
            print("No encontré el Vulkan SDK. Instálalo con: winget install --id KhronosGroup.VulkanSDK --exact",
                  file=sys.stderr)
            return 1
        os.environ["VULKAN_SDK"] = str(sdk)  # FindVulkan de CMake busca cabeceras y glslc desde aquí
    if os.name == "nt":
        environment = vcvars()
        if environment is None:
            print("No encontré Visual Studio Build Tools con C++ (vcvars64.bat).", file=sys.stderr)
            return 1
        # vcvars64 deja cl, cmake y ninja en el PATH solo dentro de esta misma consola.
        script = " && ".join([f'call "{environment}"', *(subprocess.list2cmdline(step) for step in steps)])
        # /s quita solo las comillas exteriores: las rutas con espacios conservan las suyas.
        return subprocess.run(f'cmd /d /s /c "{script}"', check=False).returncode
    for tool in ("cmake", "ninja", "ctest"):
        if shutil.which(tool) is None:
            print(f"Falta {tool}. En Fedora: sudo dnf install gcc-c++ cmake ninja-build", file=sys.stderr)
            return 1
    for step in steps:
        code = subprocess.run(step, check=False).returncode
        if code != 0:
            return code
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
