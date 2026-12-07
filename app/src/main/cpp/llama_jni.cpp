// Minimal llama.cpp JNI bridge for notifyme (M4 spike).
//
// Design choices, kept deliberately small:
//  - one handle (jlong pointer) per loaded model; CPU backend is statically
//    linked (see CMakeLists.txt), so no backend-dl path setup is needed;
//  - non-streaming: nativeComplete formats system+user with the model chat
//    template, decodes the prompt and runs the full sampling loop here,
//    returning the complete assistant text in one call;
//  - a fresh common_sampler is created for each completion so no sampling
//    history leaks between analyses.

#include <jni.h>

#include <algorithm>
#include <string>
#include <vector>
#include <unistd.h>

#include "llama.h"
#include "common.h"
#include "sampling.h"
#include "chat.h"

#include <android/log.h>

#define LOG_TAG "notifyme-llama"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr int N_THREADS_MIN      = 2;
constexpr int N_THREADS_HEADROOM = 2;
constexpr int DEFAULT_BATCH      = 512;

// prefill 分批大小（< DEFAULT_BATCH）：一批 512 个 prompt token 在真机上要十几秒，
// 只在批首/批末回报会让进度条十几秒不动；64 一批约 2-3 秒一次，足够跟手。
constexpr int PREFILL_CHUNK      = 64;

struct llama_state {
    llama_model   * model   = nullptr;
    llama_context * ctx     = nullptr;
    llama_batch     batch{};
    common_chat_templates_ptr templates;
    int             n_ctx   = 0;
};

void throw_rt(JNIEnv * env, const std::string & msg) {
    env->ThrowNew(env->FindClass("java/lang/RuntimeException"), msg.c_str());
}

int pick_threads() {
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores < 1) { cores = 1; }
    long t = cores - N_THREADS_HEADROOM;
    if (t < N_THREADS_MIN) { t = N_THREADS_MIN; }
    return static_cast<int>(t);
}

// 进度阶段，与 Kotlin 侧 LocalLlmProgress 常量保持一致。
constexpr int PHASE_PREFILL = 1;
constexpr int PHASE_DECODE  = 2;

// decode 阶段每生成这么多个 token 回报一次（JNI 往返在 8 token 量级可忽略，
// 又足以让 UI 每几百毫秒收到一次）。
constexpr int DECODE_REPORT_INTERVAL = 8;

/**
 * 调用 Kotlin 侧 LocalLlmProgressSink.onProgress(phase, current, total)。
 * 回调是可选的；Java 侧若抛异常一律清掉，绝不让异常穿过 native 栈帧
 * （穿过会让 llama 状态与 sampler 泄漏，且推理结果不可回收）。
 */
void report_progress(JNIEnv * env, jobject cb, int phase, int current, int total) {
    if (cb == nullptr) { return; }
    jclass cls = env->GetObjectClass(cb);
    if (cls == nullptr) { return; }
    jmethodID mid = env->GetMethodID(cls, "onProgress", "(III)V");
    if (mid != nullptr) {
        env->CallVoidMethod(cb, mid, static_cast<jint>(phase),
                            static_cast<jint>(current), static_cast<jint>(total));
    }
    if (env->ExceptionCheck()) { env->ExceptionClear(); }
    env->DeleteLocalRef(cls);
}

// llama.cpp / ggml 的日志默认走 stderr，Android 上看不到 —— 转到 logcat，
// 否则「prefill 解码失败」这类 native 报错没有任何现场可查。
void llama_log_to_logcat(enum ggml_log_level level, const char * text, void * user_data) {
    (void) user_data;
    // 枚举对枚举映射，不用 >= 比大小：CONT(5) 的数值大于 ERROR(4)，
    // 旧写法会把多行日志的续行按 ERROR 优先级打出，排查时误导。
    int prio;
    switch (level) {
        case GGML_LOG_LEVEL_DEBUG: prio = ANDROID_LOG_DEBUG;   break;
        case GGML_LOG_LEVEL_INFO:  prio = ANDROID_LOG_INFO;    break;
        case GGML_LOG_LEVEL_WARN:  prio = ANDROID_LOG_WARN;    break;
        case GGML_LOG_LEVEL_ERROR: prio = ANDROID_LOG_ERROR;   break;
        case GGML_LOG_LEVEL_CONT:  prio = ANDROID_LOG_VERBOSE; break; // 续行，跟随上一条
        case GGML_LOG_LEVEL_NONE:  prio = ANDROID_LOG_VERBOSE; break;
        default:                   prio = ANDROID_LOG_INFO;    break; // 未知级别不吞
    }
    __android_log_print(prio, LOG_TAG, "%s", text);
}
} // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_com_notifyme_android_LlamaJni_nativeBackendInit(JNIEnv *, jclass) {
    static bool initialized = false;
    if (initialized) { return; }
    llama_log_set(llama_log_to_logcat, nullptr);
    llama_backend_init();
    initialized = true;
    LOGI("llama backend initialized");
}

JNIEXPORT jlong JNICALL
Java_com_notifyme_android_LlamaJni_nativeCreate(
        JNIEnv * env, jclass, jstring jmodel_path, jint jn_ctx) {

    const char * model_path = env->GetStringUTFChars(jmodel_path, nullptr);
    if (!model_path) {
        throw_rt(env, "模型路径不可用（内存不足）");
        return 0;
    }
    // 先拷成 std::string 再释放：ReleaseStringUTFChars 之后原指针即失效，
    // 旧实现在错误信息里继续用它（use-after-free）。
    const std::string model_path_str(model_path);

    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = 0;
    llama_model * model = llama_model_load_from_file(model_path_str.c_str(), mparams);
    env->ReleaseStringUTFChars(jmodel_path, model_path);
    if (!model) {
        throw_rt(env, "无法加载模型: " + model_path_str);
        return 0;
    }

    auto * st = new llama_state();
    st->model = model;
    st->n_ctx = jn_ctx;

    llama_context_params cparams = llama_context_default_params();
    cparams.n_ctx           = jn_ctx;
    cparams.n_batch         = DEFAULT_BATCH;
    cparams.n_ubatch        = DEFAULT_BATCH;
    cparams.n_threads       = pick_threads();
    cparams.n_threads_batch = cparams.n_threads;
    st->ctx = llama_init_from_model(model, cparams);
    if (!st->ctx) {
        llama_model_free(model);
        delete st;
        throw_rt(env, "无法创建推理上下文（可能内存不足）");
        return 0;
    }

    st->batch     = llama_batch_init(DEFAULT_BATCH, 0, 1);
    st->templates = common_chat_templates_init(model, "");

    LOGI("model loaded, n_ctx=%d threads=%d", jn_ctx, cparams.n_threads);
    return reinterpret_cast<jlong>(st);
}

JNIEXPORT jstring JNICALL
Java_com_notifyme_android_LlamaJni_nativeComplete(
        JNIEnv * env, jclass, jlong handle,
        jstring jsystem, jstring juser, jint max_tokens, jfloat temperature,
        jobject progress) {

    auto * st = reinterpret_cast<llama_state *>(handle);
    if (!st || !st->ctx) {
        throw_rt(env, "引擎句柄无效");
        return nullptr;
    }

    const char * system = env->GetStringUTFChars(jsystem, nullptr);
    const char * user   = env->GetStringUTFChars(juser,   nullptr);

    // Build system (optional) + user messages, then apply the model template.
    std::vector<common_chat_msg> msgs;
    if (system && system[0] != '\0') {
        msgs.push_back({"system", system, {}, {}});
    }
    msgs.push_back({"user", user, {}, {}});

    env->ReleaseStringUTFChars(jsystem, system);
    env->ReleaseStringUTFChars(juser,   user);

    common_chat_templates_inputs inputs;
    inputs.messages              = msgs;
    inputs.add_generation_prompt = true;
    inputs.use_jinja             = false; // match tested legacy-template path
    std::string formatted = common_chat_templates_apply(st->templates.get(), inputs).prompt;

    // Tokenize. Template already adds any required special tokens.
    std::vector<llama_token> prompt_tokens =
        common_tokenize(st->ctx, formatted, /*add_special=*/false, /*parse_special=*/true);

    if (static_cast<int>(prompt_tokens.size()) >= st->n_ctx - 1) {
        throw_rt(env, "输入超过上下文长度，请缩短会话窗口或增大上下文");
        return nullptr;
    }

    // Fresh sampler per completion.
    common_params_sampling sparams;
    sparams.temp = temperature;
    common_sampler * sampler = common_sampler_init(st->model, sparams);

    // Independent completions must not inherit KV cache positions from the
    // previous one: the cache still holds old prompt+generated positions, and
    // decoding a fresh prompt from position 0 on top of it fails (prefill
    // decode error on the second and later calls). Clear it every time.
    llama_memory_clear(llama_get_memory(st->ctx), /*data=*/true);

    // Prefill: decode the prompt in PREFILL_CHUNK-sized chunks (batch buffer is
    // DEFAULT_BATCH, so every chunk fits), requesting logits
    // only on the very last token. The batch buffer holds DEFAULT_BATCH tokens;
    // the previous version added every prompt token in one batch, so any prompt
    // longer than that wrote past the end of the buffer (heap corruption).
    const int prompt_total = static_cast<int>(prompt_tokens.size());
    LOGI("prefill start: prompt=%d tokens, n_ctx=%d, chunk=%d", prompt_total, st->n_ctx, PREFILL_CHUNK);
    report_progress(env, progress, PHASE_PREFILL, 0, prompt_total);
    for (size_t start = 0; start < prompt_tokens.size(); start += PREFILL_CHUNK) {
        const size_t end = std::min(
            prompt_tokens.size(), start + static_cast<size_t>(PREFILL_CHUNK));
        common_batch_clear(st->batch);
        for (size_t i = start; i < end; ++i) {
            const bool want_logit = (i + 1 == prompt_tokens.size());
            common_batch_add(st->batch, prompt_tokens[i],
                             static_cast<llama_pos>(i), {0}, want_logit);
        }
        const int rc = llama_decode(st->ctx, st->batch);
        if (rc != 0) {
            LOGE("prefill decode failed: rc=%d at chunk [%zu, %zu)", rc, start, end);
            common_sampler_free(sampler);
            throw_rt(env, "prefill 解码失败");
            return nullptr;
        }
        report_progress(env, progress, PHASE_PREFILL,
                        static_cast<int>(end), prompt_total);
    }

    llama_pos position = static_cast<llama_pos>(prompt_tokens.size());
    const llama_vocab * vocab = llama_model_get_vocab(st->model);
    std::string out;
    int generated = 0;

    // 生成槽位 = 上下文窗口剩余：n_ctx - prompt 占用。旧实现无条件跑 max_tokens
    // 轮，prompt 较长且模型不吐 EOG（MiniCPM2B 真机实测会跑飞到边界）时，
    // position 越过 n_ctx 后 llama_decode 必返回非零，旧代码把它当致命错误抛
    // 「生成过程中解码失败」，整轮 S2 深分析结果丢光（S2 prefill 561 + 生成
    // 3535 = 4096 即崩；M22 逐行时间把 prefill 从 326 撑大到 561 后引爆）。
    // 钳到窗口内后，到边界等同正常到量收尾，返回已生成文本交上层截断修复。
    const int context_room = st->n_ctx - prompt_total;
    const int gen_limit    = std::min(max_tokens, context_room);
    LOGI("completion: prompt=%d tokens, n_ctx=%d, gen_limit=%d (asked max=%d)",
         prompt_total, st->n_ctx, gen_limit, max_tokens);

    report_progress(env, progress, PHASE_DECODE, 0, gen_limit);
    for (int n = 0; n < gen_limit; ++n) {
        llama_token token = common_sampler_sample(sampler, st->ctx, -1);
        common_sampler_accept(sampler, token, true);

        if (llama_vocab_is_eog(vocab, token)) {
            break;
        }
        out += common_token_to_piece(st->ctx, token);

        common_batch_clear(st->batch);
        common_batch_add(st->batch, token, position, {0}, true);
        if (llama_decode(st->ctx, st->batch) != 0) {
            common_sampler_free(sampler);
            throw_rt(env, "生成过程中解码失败");
            return nullptr;
        }
        ++position;
        ++generated;
        if (generated % DECODE_REPORT_INTERVAL == 0) {
            report_progress(env, progress, PHASE_DECODE, generated, gen_limit);
        }
    }
    // 结束（EOG / 达到上限 / 上下文窗口到边）补一次终值，UI 侧才知道生成真的收尾了。
    report_progress(env, progress, PHASE_DECODE, generated, gen_limit);

    common_sampler_free(sampler);
    return env->NewStringUTF(out.c_str());
}

JNIEXPORT void JNICALL
Java_com_notifyme_android_LlamaJni_nativeDestroy(JNIEnv *, jclass, jlong handle) {
    auto * st = reinterpret_cast<llama_state *>(handle);
    if (!st) { return; }
    st->templates.reset();
    llama_batch_free(st->batch);
    llama_free(st->ctx);
    llama_model_free(st->model);
    delete st;
}

JNIEXPORT jstring JNICALL
Java_com_notifyme_android_LlamaJni_nativeSystemInfo(JNIEnv * env, jclass) {
    return env->NewStringUTF(llama_print_system_info());
}

} // extern "C"
