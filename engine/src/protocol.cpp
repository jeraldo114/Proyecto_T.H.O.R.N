#include "protocol.h"

#include <chrono>
#include <cmath>
#include <ctime>
#include <regex>
#include <set>

namespace thorn {
namespace {

// nlohmann analiza por recursión: limitamos la profundidad antes de analizar.
bool nesting_within(const std::string & body, int limit) {
    int depth = 0;
    bool in_string = false, escaped = false;
    for (char c : body) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > limit) return false;
        } else if (c == '}' || c == ']') {
            --depth;
        }
    }
    return true;
}

const json & require_type(const json & value, json::value_t type, const char * code) {
    if (value.type() != type) throw ProtocolError(400, code);
    return value;
}

int read_int(const json & value, const char * code, long long low, long long high) {
    if (!value.is_number_integer()) throw ProtocolError(400, code);
    const long long number = value.get<long long>();
    if (number < low || number > high) throw ProtocolError(400, code);
    return static_cast<int>(number);
}

float read_float(const json & value, const char * code, double low, double high) {
    if (!value.is_number()) throw ProtocolError(400, code);
    const double number = value.get<double>();
    if (!std::isfinite(number) || number < low || number > high) throw ProtocolError(400, code);
    return static_cast<float>(number);
}

void read_options(const json & value, GenerationOptions & options) {
    require_type(value, json::value_t::object, "invalid_options");
    for (const auto & [key, item] : value.items()) {
        if (key == "num_ctx") options.num_ctx = read_int(item, "invalid_num_ctx", 256, kMaxContext);
        else if (key == "num_predict") {
            const int predict = read_int(item, "invalid_num_predict", -2, kMaxPredict);
            // -1/-2 en Ollama significan «sin límite» o «hasta llenar»; aquí, el máximo seguro.
            options.num_predict = predict <= 0 ? kMaxPredict : predict;
        }
        else if (key == "temperature") options.temperature = read_float(item, "invalid_temperature", 0.0, 2.0);
        else if (key == "top_k") options.top_k = read_int(item, "invalid_top_k", 0, 1000);
        else if (key == "top_p") options.top_p = read_float(item, "invalid_top_p", 0.0, 1.0);
        else if (key == "seed") options.seed = static_cast<uint32_t>(read_int(item, "invalid_seed", 0, 0x7FFFFFFF));
        // Una opción ignorada cambiaría la salida sin avisar: mejor rechazarla.
        else throw ProtocolError(400, "unsupported_option:" + key);
    }
}

std::optional<std::string> read_format(const json & value) {
    if (value.is_object()) return value.dump();
    if (value.is_string() && value.get<std::string>() == "json") return std::string("{}");
    if (value.is_string() && value.get<std::string>().empty()) return std::nullopt;
    throw ProtocolError(400, "invalid_format");
}

std::string read_text(const json & value, const char * code, std::size_t & total) {
    if (!value.is_string()) throw ProtocolError(400, code);
    std::string text = value.get<std::string>();
    total += text.size();
    if (total > kMaxTextBytes) throw ProtocolError(413, "text_too_large");
    return text;
}

}  // namespace

long long parse_keep_alive(const json & value) {
    if (value.is_number()) {
        const double seconds = value.get<double>();
        if (!std::isfinite(seconds)) throw ProtocolError(400, "invalid_keep_alive");
        return seconds < 0 ? -1 : static_cast<long long>(seconds * 1000.0);
    }
    if (!value.is_string()) throw ProtocolError(400, "invalid_keep_alive");
    static const std::regex pattern(R"(^(-?\d+(?:\.\d+)?)(ms|s|m|h)?$)");
    std::smatch match;
    const std::string text = value.get<std::string>();
    if (text.size() > 32 || !std::regex_match(text, match, pattern)) throw ProtocolError(400, "invalid_keep_alive");
    const double amount = std::stod(match[1].str());
    if (amount < 0) return -1;
    const std::string unit = match[2].str();
    const double scale = unit == "ms" ? 1.0 : unit == "m" ? 60000.0 : unit == "h" ? 3600000.0 : 1000.0;
    const double ms = amount * scale;
    // Más de una semana es, en la práctica, «para siempre».
    return ms > 7.0 * 24 * 3600000.0 ? -1 : static_cast<long long>(ms);
}

bool valid_model_name(const std::string & name) {
    static const std::regex pattern(R"(^[A-Za-z0-9_.:/-]{1,120}$)");
    // Un nombre es una clave del registro, no una ruta; aun así no aceptamos formas de ruta.
    return std::regex_match(name, pattern) && name.find("..") == std::string::npos
        && name.front() != '/' && name.front() != '.';
}

bool safe_relative_path(const std::string & path) {
    if (path.empty() || path.size() > 512 || path.front() == '/' || path.front() == '\\') return false;
    if (path.find(':') != std::string::npos || path.find('\0') != std::string::npos) return false;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find_first_of("/\\", start);
        const std::string part = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

std::size_t complete_utf8_prefix(const std::string & text) {
    const std::size_t size = text.size();
    // Un carácter UTF-8 ocupa hasta 4 bytes: basta mirar los últimos 3.
    for (std::size_t back = 1; back <= 3 && back <= size; ++back) {
        const unsigned char byte = static_cast<unsigned char>(text[size - back]);
        if ((byte & 0xC0) == 0x80) continue;  // byte de continuación
        std::size_t expected = 1;
        if ((byte & 0xE0) == 0xC0) expected = 2;
        else if ((byte & 0xF0) == 0xE0) expected = 3;
        else if ((byte & 0xF8) == 0xF0) expected = 4;
        return back < expected ? size - back : size;
    }
    return size;
}

bool constant_time_equals(const std::string & a, const std::string & b) {
    unsigned char difference = static_cast<unsigned char>(a.size() != b.size());
    const std::size_t size = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < size; ++i) difference |= static_cast<unsigned char>(a[i] ^ b[i]);
    return difference == 0;
}

std::string iso_timestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const std::time_t seconds = system_clock::to_time_t(now);
    const auto millis = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[40];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%S", &utc);
    char result[48];
    std::snprintf(result, sizeof result, "%s.%03lldZ", buffer, static_cast<long long>(millis));
    return result;
}

std::string dump(const json & value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

Request parse_request(RequestKind kind, const std::string & body) {
    if (!nesting_within(body, 32)) throw ProtocolError(400, "invalid_json");
    json data;
    try {
        data = json::parse(body);
    } catch (const json::exception &) {
        throw ProtocolError(400, "invalid_json");
    }
    require_type(data, json::value_t::object, "object_required");

    Request request;
    request.kind = kind;
    const std::set<std::string> allowed = kind == RequestKind::chat
        ? std::set<std::string>{"model", "messages", "stream", "format", "keep_alive", "options"}
        : std::set<std::string>{"model", "prompt", "system", "raw", "stream", "format", "keep_alive", "options"};
    std::size_t total = 0;
    for (const auto & [key, value] : data.items()) {
        if (key == "images") throw ProtocolError(400, "images_not_supported");
        if (!allowed.count(key)) throw ProtocolError(400, "unsupported_field:" + key);
        if (key == "model") {
            if (!value.is_string() || !valid_model_name(value.get<std::string>())) throw ProtocolError(400, "invalid_model");
            request.model = value.get<std::string>();
        } else if (key == "stream") {
            request.stream = require_type(value, json::value_t::boolean, "invalid_stream").get<bool>();
        } else if (key == "raw") {
            request.raw = require_type(value, json::value_t::boolean, "invalid_raw").get<bool>();
        } else if (key == "format") {
            request.schema = read_format(value);
        } else if (key == "keep_alive") {
            request.keep_alive_ms = parse_keep_alive(value);
        } else if (key == "options") {
            read_options(value, request.options);
        } else if (key == "prompt") {
            request.prompt = read_text(value, "invalid_prompt", total);
        } else if (key == "system") {
            request.system = read_text(value, "invalid_system", total);
        } else if (key == "messages") {
            require_type(value, json::value_t::array, "invalid_messages");
            if (value.empty() || value.size() > kMaxMessages) throw ProtocolError(400, "invalid_messages");
            for (const auto & item : value) {
                require_type(item, json::value_t::object, "invalid_message");
                ChatMessage message;
                for (const auto & [field, part] : item.items()) {
                    if (field == "images") throw ProtocolError(400, "images_not_supported");
                    if (field == "role") {
                        if (!part.is_string()) throw ProtocolError(400, "invalid_role");
                        message.role = part.get<std::string>();
                    } else if (field == "content") {
                        message.content = read_text(part, "invalid_content", total);
                    } else {
                        throw ProtocolError(400, "unsupported_field:messages." + field);
                    }
                }
                if (message.role != "system" && message.role != "user" && message.role != "assistant")
                    throw ProtocolError(400, "invalid_role");
                request.messages.push_back(std::move(message));
            }
        }
    }
    if (request.model.empty()) throw ProtocolError(400, "invalid_model");
    if (kind == RequestKind::chat && request.messages.empty()) throw ProtocolError(400, "invalid_messages");
    if (kind == RequestKind::generate && request.prompt.empty()) throw ProtocolError(400, "invalid_prompt");
    if (request.options.num_predict >= request.options.num_ctx) throw ProtocolError(400, "num_predict_exceeds_context");
    return request;
}

}  // namespace thorn
