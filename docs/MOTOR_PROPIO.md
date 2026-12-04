# Motor propio: thorn-engine

`thorn-engine` es el programa en C++ que reemplaza a Ollama para servir los
modelos de T.H.O.R.N. El núcleo Python sigue siendo el que decide; el motor solo
carga un modelo y genera texto cuando el núcleo se lo pide.

## Qué hace cada parte

| Pieza | Quién la escribe | Qué hace |
|---|---|---|
| `engine/src/protocol.*` | T.H.O.R.N | Valida cada petición y arma las respuestas JSON. Se prueba sin modelo. |
| `engine/src/engine.*` | T.H.O.R.N | Carga un modelo a la vez, reutiliza el prompt ya calculado, aplica la gramática y descarga el modelo cuando vence su tiempo. |
| `engine/src/main.cpp` | T.H.O.R.N | Servidor HTTP local: puerto, token, rechazo de páginas web, transmisión NDJSON. |
| llama.cpp (b12048) | ggml-org (MIT) | La matemática: leer el GGUF, calcular en CPU/GPU, tokenizar, gramáticas. |
| `core/brain/brain_host.py` (`EngineHost`) | T.H.O.R.N | Arranca el motor con un token nuevo y lo cierra al salir. |
| `tools/engine_models.py` | T.H.O.R.N | Saca los pesos del almacén de Ollama (verificando su SHA-256) y mantiene el registro. |

**llama.cpp** es la biblioteca que Ollama lleva por dentro. La compilamos
directamente en nuestro ejecutable, fijada a la misma versión del conversor que
usamos para el modelo de interacción. No se actualiza sola, no corre como
servicio aparte y solo expone lo que el motor decide.

El motor habla el mismo subconjunto del protocolo de Ollama que ya usaba Thorn
(`/api/tags`, `/api/chat`, `/api/generate`). Por eso se cambia con una variable
de entorno y se mide con las mismas herramientas.

## Ponerlo en marcha

Necesitas Visual Studio Build Tools 2022 con C++ (Windows) o `gcc-c++ cmake
ninja-build` (Fedora). En VS Code están las tareas **THORN: descargar llama.cpp
para el motor**, **THORN: compilar motor C++** y **THORN: ver modelos del motor**.

Para usar la GPU hace falta además el SDK de Vulkan: en Windows,
`winget install --id KhronosGroup.VulkanSDK --exact` (303 MB, MIT/Apache-2.0);
en Fedora, `sudo dnf install vulkan-headers vulkan-loader-devel glslc`.

```powershell
.\.venv\Scripts\python.exe tools\fetch_llama_cpp.py
.\.venv\Scripts\python.exe tools\build_engine.py --gpu vulkan   # o sin --gpu para solo CPU
.\.venv\Scripts\python.exe tools\engine_models.py export qwen2.5:1.5b --alias thorn:bastion9
.\.venv\Scripts\python.exe tools\engine_models.py register thorn-interaccion:v4-q8 thorn-interaccion-lora-v4-fusionado\modelo-q8_0.gguf
```

Después, en el `.env` privado:

```
THORN_BRAIN_ENGINE=thorn
THORN_LLM_URL=
THORN_BRAIN_AUTOSTART=1
```

Con `THORN_LLM_URL` vacío el núcleo usa `http://127.0.0.1:11435`. Al iniciar,
`EngineHost` lanza `engine/build/thorn-engine(.exe)` con un token aleatorio.
Para volver a Ollama basta `THORN_BRAIN_ENGINE=ollama`.

Si el motor se compiló con Vulkan, usa la GPU sin configurar nada; su primera
línea de registro dice «GPU» o «solo CPU». Para dejar la GPU libre (por ejemplo,
para un juego) se fuerza la CPU con `THORN_ENGINE_GPU_LAYERS=0`.

El modelo se carga con la primera consulta (unos 3 s en GPU) y se descarga
cuando vence su `keep_alive`. Los avisos y errores del motor quedan en
`logs/thorn-engine.log`, que se rota al pasar 1 MiB y nunca contiene prompts.

Thorn lanza el motor con `--watch-stdin` y le deja abierta la entrada estándar.
Si el proceso de Thorn muere, aunque sea a la fuerza, el sistema cierra esa
entrada y el motor se apaga solo: no queda huérfano ocupando la GPU ni el puerto.

## Seguridad

- Solo escucha en `127.0.0.1` o `::1`. Otra dirección se rechaza al arrancar.
- Exige `Authorization: Bearer <token>` si `THORN_ENGINE_TOKEN` está definido.
  `EngineHost` genera uno nuevo en cada arranque y lo pasa por el entorno, nunca
  como argumento visible en la lista de procesos.
- Rechaza peticiones con cabecera `Origin` o con un `Host` que no sea local: una
  página web abierta en el navegador no puede usar el modelo.
- No habla HTTPS, no descarga nada y no escribe prompts en su registro.
- Rechaza campos y opciones que no implementa (`tools`, `stop`, imágenes...):
  una opción ignorada en silencio cambiaría la respuesta sin avisar.
- Si el prompt no cabe en el contexto responde `prompt_too_long`; Ollama, en
  cambio, recorta sin avisar.
- El registro de modelos solo admite rutas relativas dentro de `.models`.
- En el CI de Linux se compila con detectores de memoria (ASan y UBSan).

## Mediciones

ASUS TUF F15, i5-12500H, RTX 3050 de 4 GB, driver NVIDIA 621.40. Cada motor se
midió solo (el otro apagado) para que no compitieran por la memoria de la GPU.

**Modelo de interacción v4 q8_0, frases escritas a mano (72):**

| | Exacta | Efectos no pedidos | Protegido | Latencia p50 / p95 |
|---|---|---|---|---|
| thorn-engine CPU, gramática completa en cada token (2026-12-02) | 90,3 % | 1/72 | 91,7 %, 0/72 | 734 / 1093 ms |
| thorn-engine CPU, gramática perezosa (2026-12-02) | 90,3 % | 1/72 | 91,7 %, 0/72 | 341 / 519 ms |
| **thorn-engine GPU Vulkan, gramática perezosa (2026-12-04)** | 91,7 % | 1/72 | 93,1 %, 0/72 | **115 / 165 ms** |
| Referencia: v3 en Ollama GPU (ver MODELO_DE_INTERACCION.md) | — | — | — | 120 / 160–175 ms |

Servir el modelo con nuestro motor no cambia lo que aprendió. La diferencia
entre CPU y GPU es una sola frase de 72: la GPU redondea distinto y eso cambió
una decisión. No es una mejora del modelo. La gramática «perezosa» elige
primero el token sin gramática y solo comprueba ese; si no respeta el formato,
filtra todo el vocabulario. Bajó el costo de la gramática de ~21 a ~11 ms por
token en CPU.

**Conversación con Qwen2.5 1.5B y el prompt real de Thorn (768 tokens), mediana
de tres preguntas con respuestas de 61 tokens (2026-12-04):**

| | Arranque en frío (con carga) | Primer token | Velocidad | Respuesta completa |
|---|---|---|---|---|
| Ollama (GPU, CUDA) | 2,6–3,5 s | 0,04 s | 127 tok/s | 0,53 s |
| **thorn-engine (GPU, Vulkan)** | 2,9 s | 0,04 s | 110 tok/s | **0,57 s** |
| thorn-engine (solo CPU, 2026-12-02) | 7 s | 0,18 s | 30 tok/s | 2,4 s |

La primera vez que el motor corre con Vulkan tarda unos 15 s más: el driver
compila los shaders de la GPU y los guarda en caché. Después arranca en menos de
3 s. El motor genera ~14 % más lento que Ollama, probablemente porque Ollama usa
CUDA y nosotros Vulkan; en una respuesta típica son unos 40 ms. Usa ~1,5 GB de
memoria de la GPU con el modelo de conversación cargado.

El motor reutiliza el prompt ya calculado entre turnos (57 de 58 tokens en la
prueba corta): el primer token del segundo turno no recalcula las reglas.

## Límites actuales

- **Vulkan frente a CUDA.** Si esos ~40 ms importan, `--gpu cuda` necesita el
  CUDA Toolkit (2,85 GB, licencia propietaria, solo NVIDIA). No se ha medido.
- **Sin visión.** `THORN_DOCUMENT_VISION_MODEL` sigue necesitando Ollama; el
  motor responde `images_not_supported`.
- Un modelo cargado a la vez y una generación a la vez. Si llega otra petición,
  espera hasta 60 s y luego responde `engine_busy`.

## Para dejar Ollama del todo

1. ~~Compilar con GPU y repetir las mediciones hasta igualar a Ollama.~~ Hecho el
   2026-12-04: mismo primer token, latencia del modelo de interacción igual o mejor.
2. Usar `THORN_BRAIN_ENGINE=thorn` en el uso diario una temporada.
3. Medir el modelo de interacción con tu voz real (prueba ciega) servido por el motor.
4. Agregar visión al motor (llama.cpp trae `mtmd`) o decidir no usarla.
5. Solo entonces desinstalar Ollama. Los pesos ya quedaron copiados en
   `.models/gguf` y no dependen de él.
