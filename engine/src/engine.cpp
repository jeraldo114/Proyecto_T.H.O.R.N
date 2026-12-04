#include "engine.h"

#include "json-schema-to-grammar.h"
#include "json.h"
#include "llama.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace thorn {
namespace {

using clock_type = std::chrono::steady_clock;

long long elapsed_ns(clock_type::time_point since) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now() - since).count();
}

struct SamplerDeleter {
    void operator()(llama_sampler * sampler) const { llama_sampler_free(sampler); }
};
using SamplerPtr = std::unique_ptr<llama_sampler, SamplerDeleter>;

// Muestreo en dos piezas: la cadena normal (top-k, temperatura...) y la gramática aparte.
struct Sampler {
    SamplerPtr chain;
    SamplerPtr grammar;  // vacío si la petición no trae format
};

Sampler build_sampler(const llama_vocab * vocab, const Request & request) {
    auto params = llama_sampler_chain_default_params();
    params.no_perf = true;
    Sampler sampler{SamplerPtr(llama_sampler_chain_init(params)), nullptr};
    llama_sampler * chain = sampler.chain.get();
    if (request.schema) {
        std::string grammar;
        try {
            grammar = json_schema_to_grammar(common_json::parse(*request.schema));
        } catch (const std::exception &) {
            throw ProtocolError(400, "invalid_format");
        }
        sampler.grammar.reset(llama_sampler_init_grammar(vocab, grammar.c_str(), "root"));
        if (!sampler.grammar) throw ProtocolError(400, "invalid_format");
    }
    const GenerationOptions & options = request.options;
    if (options.temperature <= 0.0f) {
        llama_sampler_chain_add(chain, llama_sampler_init_greedy());
    } else {
        if (options.top_k > 0) llama_sampler_chain_add(chain, llama_sampler_init_top_k(options.top_k));
        if (options.top_p < 1.0f) llama_sampler_chain_add(chain, llama_sampler_init_top_p(options.top_p, 1));
        llama_sampler_chain_add(chain, llama_sampler_init_temp(options.temperature));
        llama_sampler_chain_add(chain, llama_sampler_init_dist(options.seed));
    }
    return sampler;
}

// NOTA DEL OPERADOR: revisar la gramática contra los ~150 000 tokens de Qwen en cada
// paso costaba unos 21 ms por token en CPU. Casi siempre el token que el modelo
// elige ya respeta el formato, así que primero elegimos sin gramática y solo
// comprobamos ese token. Si no cumple, entonces sí filtramos todo el vocabulario.
// Es la misma estrategia del servidor de llama.cpp; el resultado no cambia.
llama_token sample_token(Sampler & sampler, llama_context * context, int32_t vocabulary,
                         std::vector<llama_token_data> & candidates) {
    const float * logits = llama_get_logits_ith(context, -1);
    auto fill = [&] {
        candidates.resize(static_cast<std::size_t>(vocabulary));
        for (int32_t token = 0; token < vocabulary; ++token) candidates[token] = {token, logits[token], 0.0f};
        return llama_token_data_array{candidates.data(), candidates.size(), -1, false};
    };
    // Un índice fuera de rango sería memoria inválida: se corta con un error controlado.
    auto selected = [](const llama_token_data_array & array) {
        if (array.selected < 0 || static_cast<std::size_t>(array.selected) >= array.size)
            throw ProtocolError(500, "sampling_failed");
        return array.data[array.selected];
    };
    llama_token_data_array current = fill();
    llama_sampler_apply(sampler.chain.get(), &current);
    llama_token token = selected(current).id;
    if (sampler.grammar) {
        llama_token_data single{token, 1.0f, 0.0f};
        llama_token_data_array check{&single, 1, -1, false};
        llama_sampler_apply(sampler.grammar.get(), &check);
        if (check.data[0].logit == -INFINITY) {
            current = fill();
            llama_sampler_apply(sampler.grammar.get(), &current);
            llama_sampler_apply(sampler.chain.get(), &current);
            const llama_token_data choice = selected(current);
            // Si la gramática no deja ningún token válido, aceptarlo abortaría llama.cpp.
            if (choice.logit == -INFINITY) throw ProtocolError(500, "grammar_dead_end");
            token = choice.id;
        }
        llama_sampler_accept(sampler.grammar.get(), token);
    }
    llama_sampler_accept(sampler.chain.get(), token);
    return token;
}

std::string token_piece(const llama_vocab * vocab, llama_token token) {
    char buffer[256];
    const int length = llama_token_to_piece(vocab, token, buffer, sizeof buffer, 0, false);
    if (length >= 0) return std::string(buffer, static_cast<std::size_t>(length));
    std::string large(static_cast<std::size_t>(-length), '\0');
    llama_token_to_piece(vocab, token, large.data(), -length, 0, false);
    return large;
}

}  // namespace

std::vector<ModelEntry> load_registry(const std::filesystem::path & file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("No se puede leer el registro de modelos: " + file.string());
    std::stringstream buffer;
    buffer << input.rdbuf();
    json data;
    try {
        data = json::parse(buffer.str());
    } catch (const json::exception &) {
        throw std::runtime_error("El registro de modelos no es JSON válido.");
    }
    if (!data.is_object() || !data.contains("models") || !data["models"].is_array())
        throw std::runtime_error("El registro debe tener la forma {\"models\": [...]}.");
    const std::filesystem::path base = std::filesystem::absolute(file).parent_path();
    std::vector<ModelEntry> entries;
    std::set<std::string> names;
    for (const auto & item : data["models"]) {
        if (!item.is_object() || !item.contains("name") || !item.contains("path")
                || !item["name"].is_string() || !item["path"].is_string())
            throw std::runtime_error("Cada modelo necesita name y path.");
        const std::string name = item["name"].get<std::string>();
        const std::string path = item["path"].get<std::string>();
        // NOTA DEL OPERADOR: el registro solo apunta dentro de su carpeta. Así una
        // edición equivocada no hace que el motor abra archivos de otro lugar.
        if (!valid_model_name(name)) throw std::runtime_error("Nombre de modelo inválido: " + name);
        if (!safe_relative_path(path)) throw std::runtime_error("Ruta de modelo no permitida: " + path);
        if (!names.insert(name).second) throw std::runtime_error("Modelo repetido: " + name);
        entries.push_back({name, base / std::filesystem::path(path)});
    }
    return entries;
}

Engine::Engine(std::vector<ModelEntry> registry, EngineConfig config)
    : registry_(std::move(registry)), config_(config) {
    watcher_ = std::thread([this] { watch_keep_alive(); });
}

Engine::~Engine() {
    stopping_ = true;
    watch_signal_.notify_all();
    if (watcher_.joinable()) watcher_.join();
    std::lock_guard<std::timed_mutex> lock(mutex_);
    unload_locked();
}

std::string Engine::loaded_model() const {
    std::lock_guard<std::mutex> lock(name_mutex_);
    return model_name_;
}

const ModelEntry & Engine::find(const std::string & name) const {
    for (const auto & entry : registry_) {
        if (entry.name == name) return entry;
    }
    throw ProtocolError(404, "model_not_found");
}

void Engine::unload_locked() {
    if (context_ != nullptr) llama_free(context_);
    if (model_ != nullptr) llama_model_free(model_);
    context_ = nullptr;
    model_ = nullptr;
    context_size_ = 0;
    cached_tokens_.clear();
    std::lock_guard<std::mutex> lock(name_mutex_);
    model_name_.clear();
}

void Engine::ensure_model(const ModelEntry & entry, long long & load_ns) {
    if (model_ != nullptr && model_name_ == entry.name) return;
    unload_locked();
    std::error_code error;
    if (!std::filesystem::is_regular_file(entry.path, error)) throw ProtocolError(404, "model_file_missing");
    const auto started = clock_type::now();
    auto params = llama_model_default_params();
    params.n_gpu_layers = config_.gpu_layers;
    model_ = llama_model_load_from_file(entry.path.string().c_str(), params);
    if (model_ == nullptr) throw ProtocolError(500, "model_load_failed");
    load_ns = elapsed_ns(started);
    std::lock_guard<std::mutex> lock(name_mutex_);
    model_name_ = entry.name;
}

void Engine::ensure_context(int n_ctx) {
    if (context_ != nullptr && context_size_ == n_ctx) return;
    if (context_ != nullptr) llama_free(context_);
    context_ = nullptr;
    cached_tokens_.clear();
    auto params = llama_context_default_params();
    params.n_ctx = static_cast<uint32_t>(n_ctx);
    params.n_batch = static_cast<uint32_t>(std::min(n_ctx, 512));
    params.n_threads = config_.threads;
    params.n_threads_batch = config_.threads;
    params.no_perf = true;
    context_ = llama_init_from_model(model_, params);
    if (context_ == nullptr) throw ProtocolError(500, "context_failed");
    context_size_ = n_ctx;
}

std::string Engine::render_prompt(const Request & request) const {
    if (request.kind == RequestKind::generate && request.raw) return request.prompt;
    std::vector<ChatMessage> messages = request.messages;
    if (request.kind == RequestKind::generate) {
        if (!request.system.empty()) messages.push_back({"system", request.system});
        messages.push_back({"user", request.prompt});
    }
    // La plantilla viene dentro del GGUF: es la misma con la que se entrenó el modelo.
    const char * tmpl = llama_model_chat_template(model_, nullptr);
    if (tmpl == nullptr) throw ProtocolError(500, "chat_template_missing");
    std::vector<llama_chat_message> chat;
    chat.reserve(messages.size());
    for (const auto & message : messages) chat.push_back({message.role.c_str(), message.content.c_str()});
    const int32_t needed = llama_chat_apply_template(tmpl, chat.data(), chat.size(), true, nullptr, 0);
    if (needed < 0) throw ProtocolError(500, "chat_template_unsupported");
    std::string prompt(static_cast<std::size_t>(needed), '\0');
    llama_chat_apply_template(tmpl, chat.data(), chat.size(), true, prompt.data(), needed);
    return prompt;
}

GenerationResult Engine::generate(const Request & request, const std::function<bool(const std::string &)> & on_piece) {
    const auto started = clock_type::now();
    std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
    if (!lock.try_lock_for(config_.busy_wait)) throw ProtocolError(503, "engine_busy");

    GenerationResult result;
    const ModelEntry & entry = find(request.model);
    ensure_model(entry, result.load_ns);
    ensure_context(request.options.num_ctx);
    const llama_vocab * vocab = llama_model_get_vocab(model_);

    const std::string prompt = render_prompt(request);
    const int32_t count = -llama_tokenize(vocab, prompt.data(), static_cast<int32_t>(prompt.size()), nullptr, 0, true, true);
    if (count <= 0) throw ProtocolError(400, "empty_prompt");
    std::vector<llama_token> tokens(static_cast<std::size_t>(count));
    if (llama_tokenize(vocab, prompt.data(), static_cast<int32_t>(prompt.size()), tokens.data(), count, true, true) < 0)
        throw ProtocolError(500, "tokenize_failed");
    // NOTA DEL OPERADOR: Ollama recorta en silencio lo que no cabe. Preferimos
    // decirlo: un recorte invisible hace que el modelo «olvide» sin avisar.
    if (static_cast<int>(tokens.size()) + request.options.num_predict > context_size_)
        throw ProtocolError(400, "prompt_too_long");
    result.prompt_tokens = static_cast<int>(tokens.size());

    Sampler sampler = build_sampler(vocab, request);
    const int32_t vocabulary = llama_vocab_n_tokens(vocab);
    std::vector<llama_token_data> candidates;

    try {
        // Reutiliza el prefijo ya calculado (las reglas y la personalidad casi no cambian
        // entre turnos). Siempre se decodifica al menos un token para obtener sus logits.
        std::size_t shared = 0;
        while (shared < cached_tokens_.size() && shared < tokens.size() && cached_tokens_[shared] == tokens[shared]) ++shared;
        if (shared == tokens.size()) --shared;
        llama_memory_t memory = llama_get_memory(context_);
        if (!llama_memory_seq_rm(memory, 0, static_cast<llama_pos>(shared), -1)) {
            llama_memory_clear(memory, true);
            shared = 0;
        }
        cached_tokens_.resize(shared);
        result.reused_tokens = static_cast<int>(shared);

        const auto prompt_started = clock_type::now();
        const std::size_t batch = static_cast<std::size_t>(std::min(context_size_, 512));
        for (std::size_t index = shared; index < tokens.size(); index += batch) {
            const auto size = static_cast<int32_t>(std::min(batch, tokens.size() - index));
            if (llama_decode(context_, llama_batch_get_one(tokens.data() + index, size)) != 0)
                throw ProtocolError(500, "decode_failed");
            cached_tokens_.insert(cached_tokens_.end(), tokens.begin() + static_cast<std::ptrdiff_t>(index),
                                  tokens.begin() + static_cast<std::ptrdiff_t>(index + size));
        }
        result.prompt_ns = elapsed_ns(prompt_started);

        const auto eval_started = clock_type::now();
        std::string pending;
        for (int produced = 0; produced < request.options.num_predict; ++produced) {
            llama_token token = sample_token(sampler, context_, vocabulary, candidates);
            if (llama_vocab_is_eog(vocab, token)) {
                result.done_reason = "stop";
                break;
            }
            pending += token_piece(vocab, token);
            ++result.output_tokens;
            // Un carácter como «ñ» puede llegar partido en dos tokens: solo se envía completo.
            const std::size_t ready = complete_utf8_prefix(pending);
            if (ready > 0) {
                const std::string piece = pending.substr(0, ready);
                pending.erase(0, ready);
                result.text += piece;
                if (!on_piece(piece)) {
                    result.done_reason = "cancelled";
                    break;
                }
            }
            if (llama_decode(context_, llama_batch_get_one(&token, 1)) != 0) throw ProtocolError(500, "decode_failed");
            cached_tokens_.push_back(token);
        }
        if (result.done_reason.empty()) result.done_reason = "length";
        if (!pending.empty() && result.done_reason != "cancelled") {
            result.text += pending;
            on_piece(pending);
        }
        result.eval_ns = elapsed_ns(eval_started);
    } catch (...) {
        // Tras un fallo a mitad de camino no confiamos en la memoria KV: se recalcula todo.
        llama_memory_clear(llama_get_memory(context_), true);
        cached_tokens_.clear();
        throw;
    }

    keep_alive_ms_ = request.keep_alive_ms;
    if (keep_alive_ms_ == 0) {
        unload_locked();
    } else if (keep_alive_ms_ > 0) {
        unload_at_ = clock_type::now() + std::chrono::milliseconds(keep_alive_ms_);
    }
    watch_signal_.notify_all();
    result.total_ns = elapsed_ns(started);
    return result;
}

void Engine::watch_keep_alive() {
    while (!stopping_) {
        {
            std::unique_lock<std::mutex> wait(watch_mutex_);
            watch_signal_.wait_for(wait, std::chrono::seconds(1), [this] { return stopping_.load(); });
        }
        if (stopping_) break;
        // Si hay una generación en curso, el modelo está en uso: se revisa en la próxima vuelta.
        std::unique_lock<std::timed_mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) continue;
        if (model_ != nullptr && keep_alive_ms_ > 0 && clock_type::now() >= unload_at_) unload_locked();
    }
}

}  // namespace thorn
