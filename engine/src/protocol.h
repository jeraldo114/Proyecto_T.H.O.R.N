// Protocolo del motor de T.H.O.R.N.
//
// NOTA DEL OPERADOR: el motor habla el mismo subconjunto del protocolo de Ollama que
// ya usa el núcleo Python (/api/tags, /api/chat, /api/generate). Así podemos
// cambiar de Ollama a nuestro motor con una variable de entorno y medir ambos con
// las mismas herramientas. Este archivo no carga modelos: solo valida y arma JSON,
// por eso se prueba sin GPU ni pesos.
#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace thorn {

using json = nlohmann::ordered_json;

// Error que llega al cliente como {"error": code} con su estado HTTP.
struct ProtocolError : std::runtime_error {
    int status;
    std::string code;
    ProtocolError(int status_, std::string code_)
        : std::runtime_error(code_), status(status_), code(std::move(code_)) {}
};

struct GenerationOptions {
    int num_ctx = 2048;
    int num_predict = 384;
    float temperature = 0.8f;
    int top_k = 40;
    float top_p = 0.9f;
    uint32_t seed = 0xFFFFFFFFu;  // aleatoria, como en llama.cpp
};

struct ChatMessage {
    std::string role;
    std::string content;
};

enum class RequestKind { chat, generate };

struct Request {
    RequestKind kind = RequestKind::chat;
    std::string model;
    bool stream = true;   // Ollama transmite por defecto
    bool raw = false;     // generate: el prompt ya trae el formato del modelo
    std::string prompt;   // generate
    std::string system;   // generate sin raw
    std::vector<ChatMessage> messages;  // chat
    std::optional<std::string> schema;  // JSON Schema serializado; restringe la salida
    long long keep_alive_ms = 5 * 60 * 1000;  // < 0: mantener cargado
    GenerationOptions options;
};

// Límites de una petición: el núcleo Python ya respeta márgenes menores.
constexpr int kMaxContext = 8192;
constexpr int kMaxPredict = 2048;
constexpr std::size_t kMaxMessages = 64;
constexpr std::size_t kMaxTextBytes = 64 * 1024;

Request parse_request(RequestKind kind, const std::string & body);

// "5m", "30s", "1h", "0", 120 (segundos) o negativo (para siempre).
long long parse_keep_alive(const json & value);

bool valid_model_name(const std::string & name);

// Ruta relativa sin "..", sin raíz ni unidad: el registro no puede apuntar fuera de su carpeta.
bool safe_relative_path(const std::string & path);

// Cantidad de bytes al inicio que forman caracteres UTF-8 completos.
std::size_t complete_utf8_prefix(const std::string & text);

bool constant_time_equals(const std::string & a, const std::string & b);

std::string iso_timestamp();

// JSON con UTF-8 inválido reemplazado: un token cortado nunca rompe la respuesta.
std::string dump(const json & value);

}  // namespace thorn
