// Pruebas del protocolo del motor: no cargan modelos ni necesitan GPU.
// Sin framework externo: cada CHECK que falla se cuenta y el programa sale con error.

#include "engine.h"
#include "protocol.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>

namespace {

int failures = 0;

#define CHECK(condition)                                                         \
    do {                                                                         \
        if (!(condition)) {                                                      \
            std::fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

std::string error_of(const std::function<void()> & action) {
    try {
        action();
    } catch (const thorn::ProtocolError & error) {
        return error.code;
    }
    return "";
}

using thorn::RequestKind;

void chat_request_as_sent_by_python() {
    const auto request = thorn::parse_request(RequestKind::chat, R"({
        "model": "thorn:bastion9", "stream": true, "keep_alive": "2m",
        "format": {"type": "object", "properties": {"reply": {"type": "string"}}, "required": ["reply"]},
        "options": {"num_ctx": 4096, "num_predict": 384, "temperature": 0.2},
        "messages": [{"role": "system", "content": "Reglas"}, {"role": "user", "content": "¿Qué hora es?"}]})");
    CHECK(request.model == "thorn:bastion9");
    CHECK(request.stream);
    CHECK(request.keep_alive_ms == 120000);
    CHECK(request.options.num_ctx == 4096 && request.options.num_predict == 384);
    CHECK(request.options.temperature > 0.19f && request.options.temperature < 0.21f);
    CHECK(request.messages.size() == 2 && request.messages[1].content == "¿Qué hora es?");
    CHECK(request.schema.has_value() && request.schema->find("reply") != std::string::npos);
}

void generate_request_from_evaluation_tool() {
    const auto request = thorn::parse_request(RequestKind::generate, R"({
        "model": "thorn-interaccion:v4-q8", "stream": false, "raw": true, "prompt": "<|im_start|>user\nhola",
        "format": {"type": "object"}, "keep_alive": "5m",
        "options": {"temperature": 0, "num_ctx": 512, "num_predict": 96}})");
    CHECK(request.raw && !request.stream);
    CHECK(request.options.temperature == 0.0f);
    CHECK(request.keep_alive_ms == 300000);
}

void rejects_what_the_engine_does_not_do() {
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat, "{"); }) == "invalid_json");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat, "[]"); }) == "object_required");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat,
        R"({"model":"m","messages":[{"role":"user","content":"x","images":["AAAA"]}]})"); }) == "images_not_supported");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat,
        R"({"model":"m","messages":[{"role":"tool","content":"x"}]})"); }) == "invalid_role");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat,
        R"({"model":"m","messages":[{"role":"user","content":"x"}],"tools":[]})"); }) == "unsupported_field:tools");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat,
        R"({"model":"m","messages":[{"role":"user","content":"x"}],"options":{"stop":["\n"]}})"); })
          == "unsupported_option:stop");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat,
        R"({"model":"../m","messages":[{"role":"user","content":"x"}]})"); }) == "invalid_model");
    CHECK(error_of([] { thorn::parse_request(RequestKind::chat,
        R"({"model":"m","messages":[{"role":"user","content":"x"}],"options":{"num_ctx":512,"num_predict":600}})"); })
          == "num_predict_exceeds_context");
    std::string deep = R"({"model":"m","messages":[{"role":"user","content":"x"}],"format":)";
    for (int i = 0; i < 40; ++i) deep += "[";
    CHECK(error_of([&] { thorn::parse_request(RequestKind::chat, deep); }) == "invalid_json");
    std::string huge = R"({"model":"m","prompt":")" + std::string(70000, 'a') + R"("})";
    CHECK(error_of([&] { thorn::parse_request(RequestKind::generate, huge); }) == "text_too_large");
}

void keep_alive_like_ollama() {
    using thorn::json;
    CHECK(thorn::parse_keep_alive(json("0")) == 0);
    CHECK(thorn::parse_keep_alive(json(0)) == 0);
    CHECK(thorn::parse_keep_alive(json("30s")) == 30000);
    CHECK(thorn::parse_keep_alive(json("1h")) == 3600000);
    CHECK(thorn::parse_keep_alive(json(-1)) == -1);
    CHECK(thorn::parse_keep_alive(json("-1m")) == -1);
    CHECK(thorn::parse_keep_alive(json(90)) == 90000);
    CHECK(error_of([] { thorn::parse_keep_alive(json("5 minutos")); }) == "invalid_keep_alive");
}

void paths_and_names() {
    CHECK(thorn::safe_relative_path("gguf/qwen.gguf"));
    CHECK(thorn::safe_relative_path("thorn-interaccion-lora-v4-fusionado\\modelo-q8_0.gguf"));
    CHECK(!thorn::safe_relative_path("../fuera.gguf"));
    CHECK(!thorn::safe_relative_path("gguf/../../fuera.gguf"));
    CHECK(!thorn::safe_relative_path("/etc/passwd"));
    CHECK(!thorn::safe_relative_path("C:\\Windows\\x.gguf"));
    CHECK(!thorn::safe_relative_path("gguf//doble.gguf"));
    CHECK(thorn::valid_model_name("qwen2.5:1.5b"));
    CHECK(!thorn::valid_model_name("modelo con espacios"));
}

void utf8_is_never_cut() {
    const std::string enye = "\xC3\xB1";  // ñ
    CHECK(thorn::complete_utf8_prefix("hola") == 4);
    CHECK(thorn::complete_utf8_prefix("ma" + enye.substr(0, 1)) == 2);
    CHECK(thorn::complete_utf8_prefix("ma" + enye) == 4);
    CHECK(thorn::complete_utf8_prefix("\xF0\x9F\x98") == 0);  // emoji incompleto
    CHECK(thorn::dump(thorn::json("\xC3")) == "\"\xEF\xBF\xBD\"");  // reemplazo, no excepción
}

void token_comparison() {
    CHECK(thorn::constant_time_equals("Bearer abc", "Bearer abc"));
    CHECK(!thorn::constant_time_equals("Bearer abc", "Bearer abd"));
    CHECK(!thorn::constant_time_equals("Bearer abc", "Bearer abcd"));
}

void registry_stays_in_its_folder() {
    const auto folder = std::filesystem::temp_directory_path() / "thorn-engine-registry-test";
    std::filesystem::create_directories(folder);
    const auto file = folder / "models.json";
    {
        std::ofstream(file) << R"({"models": [{"name": "thorn:bastion9", "path": "gguf/qwen.gguf"}]})";
    }
    const auto entries = thorn::load_registry(file);
    CHECK(entries.size() == 1 && entries[0].name == "thorn:bastion9");
    CHECK(entries[0].path.filename() == "qwen.gguf");
    {
        std::ofstream(file) << R"({"models": [{"name": "x", "path": "../x.gguf"}]})";
    }
    bool rejected = false;
    try { thorn::load_registry(file); } catch (const std::runtime_error &) { rejected = true; }
    CHECK(rejected);
    std::filesystem::remove_all(folder);
}

}  // namespace

int main() {
    chat_request_as_sent_by_python();
    generate_request_from_evaluation_tool();
    rejects_what_the_engine_does_not_do();
    keep_alive_like_ollama();
    paths_and_names();
    utf8_is_never_cut();
    token_comparison();
    registry_stays_in_its_folder();
    if (failures == 0) std::puts("Protocolo del motor: todas las pruebas pasan.");
    return failures == 0 ? 0 : 1;
}
