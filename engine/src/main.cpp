// thorn-engine: servidor local del motor de T.H.O.R.N.
//
// NOTA DEL OPERADOR: escucha solo en 127.0.0.1 o ::1. Rechaza peticiones con
// cabecera Origin (las manda un navegador, no el núcleo Python) y Host ajenos,
// para que una página web no pueda usar el modelo. Si THORN_ENGINE_TOKEN está
// definido, exige «Authorization: Bearer <token>» en todo. No descarga nada,
// no habla HTTPS y no guarda prompts en el registro.

#include "engine.h"
#include "protocol.h"

#include "llama.h"

#include <cpp-httplib/httplib.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace {

constexpr const char * kVersion = "thorn-engine 0.1.0";
std::atomic<httplib::Server *> g_server{nullptr};

void on_signal(int) {
    if (httplib::Server * server = g_server.load()) server->stop();
}

// llama.cpp es muy conversador; solo dejamos pasar avisos y errores.
void quiet_log(ggml_log_level level, const char * text, void *) {
    if (level == GGML_LOG_LEVEL_WARN || level == GGML_LOG_LEVEL_ERROR) std::fputs(text, stderr);
}

struct Options {
    std::filesystem::path models;
    std::string host = "127.0.0.1";
    int port = 11435;
    thorn::EngineConfig engine;
    bool gpu_layers_given = false;  // sin --gpu-layers: GPU completa si el motor se compiló con ella
    bool watch_stdin = false;       // apagarse cuando el proceso padre cierre la entrada estándar
};

[[noreturn]] void usage(const char * problem) {
    std::cerr << problem << "\n"
              << "Uso: thorn-engine --models <models.json> [--host 127.0.0.1|::1] [--port 11435]\n"
              << "                  [--threads N] [--gpu-layers N] [--watch-stdin]\n"
              << "El token opcional se lee de THORN_ENGINE_TOKEN (nunca por argumento).\n";
    std::exit(2);
}

int parse_number(const char * text, int low, int high, const char * name) {
    char * end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < low || value > high) usage((std::string("Valor inválido para ") + name).c_str());
    return static_cast<int>(value);
}

Options parse_arguments(int argc, char ** argv) {
    Options options;
    const unsigned cores = std::thread::hardware_concurrency();
    options.engine.threads = cores > 1 ? static_cast<int>(cores / 2) : 1;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--watch-stdin") {
            options.watch_stdin = true;
            continue;
        }
        if (i + 1 >= argc) usage(("Falta el valor de " + flag).c_str());
        const char * value = argv[++i];
        if (flag == "--models") options.models = value;
        else if (flag == "--host") options.host = value;
        else if (flag == "--port") options.port = parse_number(value, 1024, 65535, "--port");
        else if (flag == "--threads") options.engine.threads = parse_number(value, 1, 64, "--threads");
        else if (flag == "--gpu-layers") {
            options.engine.gpu_layers = parse_number(value, -1, 999, "--gpu-layers");
            options.gpu_layers_given = true;
        }
        else usage(("Opción desconocida: " + flag).c_str());
    }
    if (options.models.empty()) usage("Falta --models.");
    if (options.host != "127.0.0.1" && options.host != "::1") usage("El motor solo escucha en 127.0.0.1 o ::1.");
    return options;
}

void send_error(httplib::Response & response, int status, const std::string & code) {
    response.status = status;
    response.set_content(thorn::dump({{"error", code}}), "application/json");
}

thorn::json statistics(const thorn::GenerationResult & result, const std::string & model) {
    return {
        {"model", model}, {"created_at", thorn::iso_timestamp()}, {"done", true},
        {"done_reason", result.done_reason}, {"total_duration", result.total_ns},
        {"load_duration", result.load_ns}, {"prompt_eval_count", result.prompt_tokens},
        {"prompt_eval_duration", result.prompt_ns}, {"eval_count", result.output_tokens},
        {"eval_duration", result.eval_ns}, {"prompt_cached_count", result.reused_tokens},
    };
}

// Fragmento con la misma forma que Ollama: message.content en chat, response en generate.
thorn::json piece_json(const thorn::Request & request, const std::string & text, bool done) {
    thorn::json value = {{"model", request.model}, {"created_at", thorn::iso_timestamp()}};
    if (request.kind == thorn::RequestKind::chat) value["message"] = {{"role", "assistant"}, {"content", text}};
    else value["response"] = text;
    value["done"] = done;
    return value;
}

void handle_generation(thorn::Engine & engine, thorn::RequestKind kind, const httplib::Request & http,
                       httplib::Response & response) {
    thorn::Request request;
    try {
        request = thorn::parse_request(kind, http.body);
    } catch (const thorn::ProtocolError & error) {
        return send_error(response, error.status, error.code);
    }
    if (!request.stream) {
        try {
            const auto result = engine.generate(request, [](const std::string &) { return true; });
            thorn::json value = statistics(result, request.model);
            const thorn::json content = piece_json(request, result.text, true);
            if (kind == thorn::RequestKind::chat) value["message"] = content["message"];
            else value["response"] = content["response"];
            response.set_content(thorn::dump(value), "application/json");
        } catch (const thorn::ProtocolError & error) {
            send_error(response, error.status, error.code);
        } catch (const std::exception &) {
            send_error(response, 500, "engine_failed");
        }
        return;
    }
    // Transmisión NDJSON: si el cliente se desconecta, write falla y la generación se corta.
    response.set_chunked_content_provider("application/x-ndjson",
        [&engine, request](size_t, httplib::DataSink & sink) {
            auto write = [&sink](const thorn::json & value) {
                const std::string line = thorn::dump(value) + "\n";
                return sink.write(line.data(), line.size());
            };
            try {
                const auto result = engine.generate(request, [&](const std::string & piece) {
                    return write(piece_json(request, piece, false));
                });
                if (result.done_reason != "cancelled") {
                    thorn::json last = statistics(result, request.model);
                    const thorn::json empty = piece_json(request, "", true);
                    if (request.kind == thorn::RequestKind::chat) last["message"] = empty["message"];
                    else last["response"] = "";
                    write(last);
                }
            } catch (const thorn::ProtocolError & error) {
                write({{"error", error.code}});
            } catch (const std::exception &) {
                write({{"error", "engine_failed"}});
            }
            sink.done();
            return true;
        });
}

}  // namespace

int main(int argc, char ** argv) {
    Options options = parse_arguments(argc, argv);
    const char * token_value = std::getenv("THORN_ENGINE_TOKEN");
    const std::string token = token_value != nullptr ? token_value : "";
    if (!token.empty() && token.size() < 16) usage("THORN_ENGINE_TOKEN debe tener al menos 16 caracteres.");

    std::vector<thorn::ModelEntry> registry;
    try {
        registry = thorn::load_registry(options.models);
    } catch (const std::exception & error) {
        std::cerr << error.what() << "\n";
        return 1;
    }

    llama_log_set(quiet_log, nullptr);
    llama_backend_init();
    // NOTA DEL OPERADOR: un motor compilado con Vulkan o CUDA usa la GPU sin configurar nada.
    // Con --gpu-layers 0 se fuerza la CPU (por ejemplo, para dejar la GPU a un juego).
    const bool gpu = llama_supports_gpu_offload();
    if (!options.gpu_layers_given) options.engine.gpu_layers = gpu ? -1 : 0;
    int exit_code = 0;
    {
        thorn::Engine engine(registry, options.engine);
        httplib::Server server;
        g_server = &server;
        server.new_task_queue = [] { return new httplib::ThreadPool(4); };
        server.set_payload_max_length(1024 * 1024);
        server.set_read_timeout(30, 0);
        server.set_write_timeout(120, 0);

        const std::string port = std::to_string(options.port);
        server.set_pre_routing_handler([&](const httplib::Request & request, httplib::Response & response) {
            const std::string host = request.get_header_value("Host");
            const bool local_host = host == "127.0.0.1:" + port || host == "localhost:" + port || host == "[::1]:" + port;
            if (!local_host || request.has_header("Origin")) {
                send_error(response, 403, "forbidden_origin");
                return httplib::Server::HandlerResponse::Handled;
            }
            if (!token.empty()) {
                const std::string expected = "Bearer " + token;
                if (!thorn::constant_time_equals(request.get_header_value("Authorization"), expected)) {
                    send_error(response, 401, "unauthorized");
                    return httplib::Server::HandlerResponse::Handled;
                }
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });

        server.Get("/api/version", [](const httplib::Request &, httplib::Response & response) {
            response.set_content(thorn::dump({{"version", kVersion}}), "application/json");
        });
        server.Get("/api/tags", [&engine](const httplib::Request &, httplib::Response & response) {
            thorn::json models = thorn::json::array();
            for (const auto & entry : engine.registry()) {
                std::error_code error;
                const auto size = std::filesystem::file_size(entry.path, error);
                if (error) continue;  // solo se anuncian modelos cuyo archivo existe
                models.push_back({{"name", entry.name}, {"model", entry.name}, {"size", size},
                                  {"details", {{"format", "gguf"}}}});
            }
            thorn::json value = {{"models", models}};
            const std::string loaded = engine.loaded_model();
            if (!loaded.empty()) value["loaded"] = loaded;
            response.set_content(thorn::dump(value), "application/json");
        });
        server.Post("/api/chat", [&engine](const httplib::Request & request, httplib::Response & response) {
            handle_generation(engine, thorn::RequestKind::chat, request, response);
        });
        server.Post("/api/generate", [&engine](const httplib::Request & request, httplib::Response & response) {
            handle_generation(engine, thorn::RequestKind::generate, request, response);
        });
        server.set_error_handler([](const httplib::Request &, httplib::Response & response) {
            if (response.body.empty()) send_error(response, response.status, response.status == 404 ? "not_found" : "http_error");
        });

        // NOTA DEL OPERADOR: en Windows, cerrar a la fuerza el proceso de Thorn no cierra
        // a sus hijos. Con --watch-stdin, Thorn nos deja abierta la entrada estándar: si
        // Thorn muere, el sistema la cierra, leemos fin de archivo y nos apagamos. Así el
        // motor nunca queda huérfano ocupando la GPU y el puerto.
        if (options.watch_stdin) {
            std::thread([] {
                char ignored;
                while (std::cin.get(ignored)) {}
                if (httplib::Server * server = g_server.load()) server->stop();
            }).detach();
        }
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        std::cerr << kVersion << " escuchando en " << options.host << ":" << port << " con "
                  << registry.size() << " modelo(s) registrados, " << options.engine.threads << " hilos, "
                  << (gpu && options.engine.gpu_layers != 0 ? "GPU" : "solo CPU")
                  << (token.empty() ? "" : ", con token") << ".\n";
        if (!server.listen(options.host, options.port)) {
            std::cerr << "No se pudo abrir " << options.host << ":" << port << " (¿puerto ocupado?).\n";
            exit_code = 1;
        }
        g_server = nullptr;
    }
    llama_backend_free();
    return exit_code;
}
