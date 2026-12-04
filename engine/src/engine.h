// Motor de inferencia de T.H.O.R.N sobre llama.cpp.
//
// NOTA DEL OPERADOR: un solo modelo cargado a la vez y una generación a la vez.
// En la RTX 3050 de 4 GB y 16 GB de RAM no caben dos modelos con holgura; el
// núcleo Python ya serializa sus consultas. Si llega otra petición, espera un
// plazo y después responde «engine_busy»: nunca se mezclan dos conversaciones.
#pragma once

#include "protocol.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct llama_model;
struct llama_context;

namespace thorn {

struct ModelEntry {
    std::string name;
    std::filesystem::path path;
};

// models.json: {"models": [{"name": "...", "path": "relativa/al/archivo.gguf"}]}
std::vector<ModelEntry> load_registry(const std::filesystem::path & file);

struct EngineConfig {
    int threads = 4;
    int gpu_layers = 0;  // 0: solo CPU; -1: todas las capas que quepan en la GPU
    std::chrono::milliseconds busy_wait{60000};
};

struct GenerationResult {
    std::string text;
    std::string done_reason;  // stop | length | cancelled
    int prompt_tokens = 0;
    int reused_tokens = 0;    // prefijo que ya estaba calculado en la memoria del contexto
    int output_tokens = 0;
    long long load_ns = 0, prompt_ns = 0, eval_ns = 0, total_ns = 0;
};

class Engine {
public:
    Engine(std::vector<ModelEntry> registry, EngineConfig config);
    ~Engine();
    Engine(const Engine &) = delete;
    Engine & operator=(const Engine &) = delete;

    const std::vector<ModelEntry> & registry() const { return registry_; }
    std::string loaded_model() const;

    // on_piece recibe texto UTF-8 completo; si devuelve false (cliente desconectado), se corta.
    GenerationResult generate(const Request & request, const std::function<bool(const std::string &)> & on_piece);

private:
    const ModelEntry & find(const std::string & name) const;
    void ensure_model(const ModelEntry & entry, long long & load_ns);
    void ensure_context(int n_ctx);
    void unload_locked();
    std::string render_prompt(const Request & request) const;
    void watch_keep_alive();

    std::vector<ModelEntry> registry_;
    EngineConfig config_;
    mutable std::timed_mutex mutex_;
    llama_model * model_ = nullptr;
    llama_context * context_ = nullptr;
    std::string model_name_;
    mutable std::mutex name_mutex_;  // /api/tags lee el nombre sin esperar a una generación
    int context_size_ = 0;
    std::vector<int32_t> cached_tokens_;  // lo que ya está en la memoria KV, en orden
    long long keep_alive_ms_ = -1;
    std::chrono::steady_clock::time_point unload_at_{};

    std::atomic<bool> stopping_{false};
    std::mutex watch_mutex_;
    std::condition_variable watch_signal_;
    std::thread watcher_;
};

}  // namespace thorn
