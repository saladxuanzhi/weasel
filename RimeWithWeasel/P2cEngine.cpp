#include "stdafx.h"
#include <P2cEngine.h>

#include <chrono>
#include <algorithm>
#include <sstream>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

// weasel_p2c.dll 的 C 接口，与 weasel-neural/include/p2c.h 一致。
// 这里刻意不 include 那个头文件：dll 是可选的，编 weasel 时不一定在旁边。
namespace {

typedef void P2cHandle;
typedef void TrigramHandle;
typedef void ZhiyiHandle;

struct CorrectionCandidate {
  char* text;
  char* corrected_keys;
  double score;
};

struct P2cCandidate {
  char* text;
  double score;
};

std::string UTF16toUTF8(const std::wstring& w) {
  if (w.empty())
    return std::string();
  int len = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr,
                                  0, nullptr, nullptr);
  std::string out(len, '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &out[0], len,
                        nullptr, nullptr);
  return out;
}

std::wstring UTF8toUTF16(const char* s) {
  if (!s || !*s)
    return std::wstring();
  int len = ::MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  if (len <= 1)
    return std::wstring();
  std::wstring out(len - 1, L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], len);
  return out;
}

}  // namespace

namespace weasel {

struct P2cEngine::Impl {
  // 一条算好的结果：与当时登记的 keys 绑在一起，输入一变就不再用
  struct Stored {
    std::string keys;
    std::vector<std::wstring> texts;
    std::wstring spelling;
    int mixed_position = 0;
    unsigned long long seq = 0;
  };

  // 一条算好的致一结果：与当时登记的 identity 绑在一起
  struct ZhiyiStored {
    std::string identity;
    std::vector<double> scores;
    unsigned long long seq = 0;
  };

  typedef const char* (__cdecl *LastErrorFn)(void);
  typedef P2cHandle* (__cdecl *LoadFn)(const char*);
  typedef void (__cdecl *FreeFn)(P2cHandle*);
  typedef int (__cdecl *ConvertFn)(P2cHandle*, const char*, int, int, P2cCandidate**);
  typedef void (__cdecl *FreeCandidatesFn)(P2cCandidate*, int);
  typedef int (__cdecl *P2cScoreFn)(P2cHandle*,
                                    const char*,
                                    const char* const*,
                                    int,
                                    double*);

  typedef TrigramHandle* (__cdecl *TrigramLoadFn)(const char*);
  typedef void (__cdecl *TrigramFreeFn)(TrigramHandle*);
  typedef int (__cdecl *TrigramScoreFn)(TrigramHandle*,
                                        const char*,
                                        const char* const*,
                                        int,
                                        double*);
  typedef int (__cdecl *TrigramLastWordFn)(TrigramHandle*,
                                           const char*,
                                           char*,
                                           int);

  typedef ZhiyiHandle* (__cdecl *ZhiyiLoadFn)(const char*);
  typedef void (__cdecl *ZhiyiFreeFn)(ZhiyiHandle*);
  typedef int (__cdecl *ZhiyiScoreFn)(ZhiyiHandle*,
                                      const char*,
                                      const char*,
                                      const char* const*,
                                      const char* const*,
                                      int,
                                      double*);

  Config config;
  void* module = nullptr;
  P2cHandle* handle = nullptr;
  TrigramHandle* trigram_handle = nullptr;
  ZhiyiHandle* zhiyi_handle = nullptr;
  std::wstring error;

  LastErrorFn last_error = nullptr;
  LoadFn load = nullptr;
  FreeFn free = nullptr;
  int (__cdecl *needs)(const char*) = nullptr;
  int (__cdecl *correct)(P2cHandle*, TrigramHandle*, const char*, const char*,
                         int, CorrectionCandidate**) = nullptr;
  void (__cdecl *free_correction)(CorrectionCandidate*, int) = nullptr;
  int (__cdecl *mixed_predict)(TrigramHandle*, const char*, const char*, int, int, int, int, char*, int) = nullptr;
  int request_mode = -1;
  std::string request_preference;
  bool request_prefix = false;
  bool request_correction = false;
  std::string request_context;
  ConvertFn convert = nullptr;
  FreeCandidatesFn free_candidates = nullptr;
  P2cScoreFn p2c_score = nullptr;

  TrigramLoadFn trigram_load = nullptr;
  TrigramFreeFn trigram_free = nullptr;
  TrigramScoreFn trigram_score_candidates = nullptr;
  TrigramLastWordFn trigram_last_word = nullptr;

  ZhiyiLoadFn zhiyi_load = nullptr;
  ZhiyiFreeFn zhiyi_free = nullptr;
  ZhiyiScoreFn zhiyi_score_candidates = nullptr;

  std::thread worker, zhiyi_worker;
  mutable std::mutex mutex;
  std::condition_variable cv;
  bool stopping = false;

  // 待处理请求：同一会话以最后一次为准
  uintptr_t request_key = 0;
  std::string request_keys;
  unsigned long long request_seq = 0;
  unsigned long long done_seq = 0;
  std::chrono::steady_clock::time_point request_time{};

  uintptr_t zhiyi_request_key = 0;
  std::string zhiyi_request_identity;
  std::string zhiyi_request_context;
  bool zhiyi_request_calibrate = false;
  std::string zhiyi_request_keys;
  std::vector<std::string> zhiyi_request_candidates;
  std::vector<std::string> zhiyi_request_syllables;
  unsigned long long zhiyi_request_seq = 0;
  unsigned long long zhiyi_done_seq = 0;
  std::chrono::steady_clock::time_point zhiyi_request_time{};

  std::map<uintptr_t, Stored> results;
  std::map<uintptr_t, ZhiyiStored> zhiyi_results;

  ReadyCallback ready = nullptr;
  void* ready_context = nullptr;
};

P2cEngine::P2cEngine() : m_impl(new Impl) {}

P2cEngine::~P2cEngine() {
  Stop();
}

bool P2cEngine::available() const {
  return m_impl->handle != nullptr;
}

bool P2cEngine::mixed_available() const {
  return m_impl->config.mixed && m_impl->mixed_predict;
}

bool P2cEngine::CanMix(const std::string& raw) const {
  return mixed_available() && int(raw.size()) >= m_impl->config.mixed_min &&
      int(raw.size()) <= m_impl->config.mixed_max &&
      std::all_of(raw.begin(), raw.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
      });
}

bool P2cEngine::trigram_available() const {
  return m_impl->trigram_handle != nullptr;
}

bool P2cEngine::zhiyi_available() const {
  return m_impl->zhiyi_handle != nullptr;
}

std::wstring P2cEngine::error() const {
  return m_impl->error;
}

bool P2cEngine::ScoreTrigram(const std::string& context_utf8,
                             const std::vector<std::string>& candidates_utf8,
                             std::vector<double>* out_scores) const {
  if (m_impl->trigram_handle == nullptr ||
      m_impl->trigram_score_candidates == nullptr ||
      candidates_utf8.empty() || !out_scores)
    return false;
  std::vector<const char*> ptrs;
  ptrs.reserve(candidates_utf8.size());
  for (const auto& c : candidates_utf8)
    ptrs.push_back(c.c_str());
  out_scores->assign(candidates_utf8.size(), 0.0);
  int ret = m_impl->trigram_score_candidates(
      m_impl->trigram_handle, context_utf8.c_str(), ptrs.data(),
      static_cast<int>(ptrs.size()), out_scores->data());
  if (ret < 0) {
    out_scores->clear();
    return false;
  }
  return true;
}

bool P2cEngine::ScoreP2c(const std::string& keys,
                         const std::vector<std::string>& candidates_utf8,
                         std::vector<double>* out_scores) const {
  if (m_impl->handle == nullptr || m_impl->p2c_score == nullptr ||
      keys.empty() || candidates_utf8.empty() || !out_scores)
    return false;
  std::vector<const char*> ptrs;
  ptrs.reserve(candidates_utf8.size());
  for (const auto& c : candidates_utf8)
    ptrs.push_back(c.c_str());
  out_scores->assign(candidates_utf8.size(), 0.0);
  int ret = m_impl->p2c_score(m_impl->handle, keys.c_str(), ptrs.data(),
                              static_cast<int>(ptrs.size()), out_scores->data());
  if (ret < 0) {
    out_scores->clear();
    return false;
  }
  return true;
}

void P2cEngine::SetReadyCallback(ReadyCallback cb, void* context) {
  m_impl->ready = cb;
  m_impl->ready_context = context;
}

bool P2cEngine::NeedsCorrection(const std::string& keys) const {
  const auto& cfg = m_impl->config;
  return cfg.correction && m_impl->handle && m_impl->needs && m_impl->correct &&
      m_impl->free_correction && (int)keys.size() >= cfg.correction_min &&
      (int)keys.size() <= cfg.correction_max && m_impl->needs(keys.c_str());
}

bool P2cEngine::WorthAsking(const std::string& keys, bool allow_correction) const {
  if (m_impl->handle == nullptr)
    return false;
  if ((int)keys.size() < m_impl->config.min_keys)
    return allow_correction && NeedsCorrection(keys);
  for (char c : keys) {
    if (c < 'a' || c > 'z')
      return false;
  }
  return true;
}

bool P2cEngine::Start(const Config& config) {
  Stop();
  m_impl->config = config;
  m_impl->error.clear();

  if (config.dll_path.empty()) {
    m_impl->error = L"没有配置 dll 路径";
    return false;
  }
  if (config.model_path.empty() && config.trigram_model_path.empty() &&
      config.zhiyi_model_dir.empty() && !config.mixed) {
    m_impl->error = L"没有配置模型路径";
    return false;
  }

  HMODULE module = ::LoadLibraryW(config.dll_path.c_str());
  if (!module) {
    m_impl->error = L"加载 " + config.dll_path + L" 失败，错误码 " +
                    std::to_wstring(::GetLastError());
    return false;
  }
#ifdef _WIN32
  // Rust inference uses process-wide Rayon pools. Keep thread entry points
  // mapped across Stop/Start (redeploy), even after model handles are freed.
  HMODULE pinned = nullptr;
  if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(module), &pinned)) {
    ::FreeLibrary(module);
    m_impl->error = L"Cannot retain neural runtime";
    return false;
  }
#endif
  m_impl->module = module;

  auto opt_bind = [&](auto& fn, const char* name) {
    fn = reinterpret_cast<std::decay_t<decltype(fn)>>(
        ::GetProcAddress(module, name));
  };
  opt_bind(m_impl->last_error, "p2c_last_error");
  opt_bind(m_impl->load, "p2c_load");
  opt_bind(m_impl->free, "p2c_free");
  opt_bind(m_impl->mixed_predict, "mixed_predict");
  opt_bind(m_impl->needs, "p2c_needs_correction");
  opt_bind(m_impl->correct, "p2c_correct");
  opt_bind(m_impl->free_correction, "p2c_correction_free");
  opt_bind(m_impl->convert, "p2c_convert");
  opt_bind(m_impl->free_candidates, "p2c_candidates_free");
  opt_bind(m_impl->p2c_score, "p2c_score");

  opt_bind(m_impl->trigram_load, "trigram_load");
  opt_bind(m_impl->trigram_free, "trigram_free");
  opt_bind(m_impl->trigram_score_candidates, "trigram_score_candidates");
  opt_bind(m_impl->trigram_last_word, "trigram_last_word");

  opt_bind(m_impl->zhiyi_load, "zhiyi_load");
  opt_bind(m_impl->zhiyi_free, "zhiyi_free");
  opt_bind(m_impl->zhiyi_score_candidates, "zhiyi_score_candidates");

  std::wstring first_err;
  auto record_err = [&](const std::wstring& msg) {
    if (first_err.empty())
      first_err = msg;
  };

  if (!config.model_path.empty()) {
    if (m_impl->load && m_impl->free && m_impl->convert &&
        m_impl->free_candidates) {
      std::string model_utf8 = UTF16toUTF8(config.model_path);
      m_impl->handle = m_impl->load(model_utf8.c_str());
      if (!m_impl->handle) {
        const char* reason = m_impl->last_error ? m_impl->last_error() : "";
        record_err(L"加载模型失败：" + UTF8toUTF16(reason));
      }
    } else {
      record_err(L"dll 里找不到 p2c 导出函数");
    }
  }

  if (!config.trigram_model_path.empty() && m_impl->trigram_load &&
      m_impl->trigram_free && m_impl->trigram_score_candidates) {
    std::string trigram_utf8 = UTF16toUTF8(config.trigram_model_path);
    m_impl->trigram_handle = m_impl->trigram_load(trigram_utf8.c_str());
    if (!m_impl->trigram_handle) {
      const char* reason = m_impl->last_error ? m_impl->last_error() : "";
      record_err(L"加载 trigram 模型失败：" + UTF8toUTF16(reason));
    }
  }

  if (!config.zhiyi_model_dir.empty() && m_impl->zhiyi_load &&
      m_impl->zhiyi_free && m_impl->zhiyi_score_candidates) {
    std::string zhiyi_utf8 = UTF16toUTF8(config.zhiyi_model_dir);
    m_impl->zhiyi_handle = m_impl->zhiyi_load(zhiyi_utf8.c_str());
    if (!m_impl->zhiyi_handle) {
      const char* reason = m_impl->last_error ? m_impl->last_error() : "";
      record_err(L"加载 zhiyi 模型失败：" + UTF8toUTF16(reason));
    }
  }

  if (!m_impl->handle && !m_impl->trigram_handle && !m_impl->zhiyi_handle && !mixed_available()) {
    m_impl->error =
        first_err.empty() ? L"未能加载任何模型或 dll 缺少对应导出" : first_err;
    Stop();
    return false;
  }

  m_impl->error = first_err;
  m_impl->stopping = false;
  m_impl->done_seq = m_impl->request_seq;
  m_impl->zhiyi_done_seq = m_impl->zhiyi_request_seq;
  if (m_impl->handle || mixed_available())
    m_impl->worker = std::thread(&P2cEngine::_Worker, this, false);
  if (m_impl->zhiyi_handle)
    m_impl->zhiyi_worker = std::thread(&P2cEngine::_Worker, this, true);
  return true;
}

void P2cEngine::Stop() {
  if (m_impl->worker.joinable() || m_impl->zhiyi_worker.joinable()) {
    {
      std::lock_guard<std::mutex> lock(m_impl->mutex);
      m_impl->stopping = true;
    }
    m_impl->cv.notify_all();
    if (m_impl->worker.joinable()) m_impl->worker.join();
    if (m_impl->zhiyi_worker.joinable()) m_impl->zhiyi_worker.join();
  }
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->results.clear();
    m_impl->zhiyi_results.clear();
    m_impl->request_keys.clear();
    m_impl->zhiyi_request_identity.clear();
    m_impl->zhiyi_request_context.clear();
    m_impl->zhiyi_request_keys.clear();
    m_impl->zhiyi_request_candidates.clear();
    m_impl->zhiyi_request_syllables.clear();
  }
  if (m_impl->handle && m_impl->free)
    m_impl->free(m_impl->handle);
  m_impl->handle = nullptr;
  if (m_impl->trigram_handle && m_impl->trigram_free)
    m_impl->trigram_free(m_impl->trigram_handle);
  m_impl->trigram_handle = nullptr;
  if (m_impl->zhiyi_handle && m_impl->zhiyi_free)
    m_impl->zhiyi_free(m_impl->zhiyi_handle);
  m_impl->zhiyi_handle = nullptr;
  if (m_impl->module)
    ::FreeLibrary((HMODULE)m_impl->module);
  m_impl->module = nullptr;
  m_impl->last_error = nullptr;
  m_impl->load = nullptr;
  m_impl->free = nullptr;
  m_impl->mixed_predict = nullptr;
  m_impl->convert = nullptr;
  m_impl->free_candidates = nullptr;
  m_impl->p2c_score = nullptr;
  m_impl->trigram_load = nullptr;
  m_impl->trigram_free = nullptr;
  m_impl->trigram_score_candidates = nullptr;
  m_impl->trigram_last_word = nullptr;
  m_impl->zhiyi_load = nullptr;
  m_impl->zhiyi_free = nullptr;
  m_impl->zhiyi_score_candidates = nullptr;
}

void P2cEngine::Request(uintptr_t session_key, const std::string& keys,
                        bool correction, const std::string& context,
                        int mixed_mode, const std::string& preferred,
                        bool prefix_match) {
  if (!CanMix(keys))
    mixed_mode = -1;
  if (m_impl->handle == nullptr && mixed_mode < 0)
    return;
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->request_key = session_key;
    m_impl->request_keys = keys;
    m_impl->request_correction = correction && NeedsCorrection(keys);
    m_impl->request_context = context;
    m_impl->request_mode = mixed_mode;
    m_impl->request_preference = preferred;
    m_impl->request_prefix = prefix_match;
    m_impl->request_time = std::chrono::steady_clock::now();
    ++m_impl->request_seq;
  }
  m_impl->cv.notify_all();
}

void P2cEngine::RequestZhiyi(uintptr_t session_key,
                             const std::string& identity,
                             const std::string& context_utf8,
                             const std::string& keys,
                             const std::vector<std::string>& candidates_utf8,
                             const std::vector<std::string>& syllables_utf8,
                             bool calibrate) {
  if (m_impl->zhiyi_handle == nullptr || m_impl->zhiyi_score_candidates == nullptr ||
      candidates_utf8.empty())
    return;
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->zhiyi_request_key = session_key;
    m_impl->zhiyi_request_identity = identity;
    m_impl->zhiyi_request_context = context_utf8;
    m_impl->zhiyi_request_calibrate = calibrate;
    m_impl->zhiyi_request_keys = keys;
    m_impl->zhiyi_request_candidates = candidates_utf8;
    m_impl->zhiyi_request_syllables = syllables_utf8;
    m_impl->zhiyi_request_time = std::chrono::steady_clock::now();
    ++m_impl->zhiyi_request_seq;
  }
  m_impl->cv.notify_all();
}

void P2cEngine::Clear(uintptr_t session_key) {
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  m_impl->results.erase(session_key);
  if (m_impl->request_key == session_key) {
    ++m_impl->request_seq;
    m_impl->done_seq = m_impl->request_seq;
  }
  m_impl->zhiyi_results.erase(session_key);
  if (m_impl->zhiyi_request_key == session_key) {
    ++m_impl->zhiyi_request_seq;
    m_impl->zhiyi_done_seq = m_impl->zhiyi_request_seq;
  }
}

void P2cEngine::ClearAll() {
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  m_impl->results.clear();
  ++m_impl->request_seq;
  m_impl->done_seq = m_impl->request_seq;
  m_impl->zhiyi_results.clear();
  ++m_impl->zhiyi_request_seq;
  m_impl->zhiyi_done_seq = m_impl->zhiyi_request_seq;
}

bool P2cEngine::Result(uintptr_t session_key,
                       const std::string& keys,
                       std::vector<std::wstring>* texts, std::wstring* spelling,
                       int* mixed_position) const {
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  auto it = m_impl->results.find(session_key);
  if (it == m_impl->results.end() || it->second.keys != keys)
    return false;
  if (mixed_position)
    *mixed_position = it->second.mixed_position;
  if (spelling)
    *spelling = it->second.spelling;
  if (texts)
    *texts = it->second.texts;
  return true;
}

bool P2cEngine::ZhiyiResult(uintptr_t session_key,
                            const std::string& identity,
                            std::vector<double>* out_scores) const {
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  auto it = m_impl->zhiyi_results.find(session_key);
  if (it == m_impl->zhiyi_results.end() || it->second.identity != identity)
    return false;
  if (out_scores)
    *out_scores = it->second.scores;
  return true;
}

void P2cEngine::_Worker(bool run_zhiyi) {
  const int debounce =
      m_impl->config.debounce_ms > 0 ? m_impl->config.debounce_ms : 80;
  const int beam = m_impl->config.beam > 0 ? m_impl->config.beam : 5;

  for (;;) {

    bool correction = false;
    int mode = -1;
    std::string preferred;
    bool prefix_match = false;
    std::string context;
    uintptr_t key = 0;
    std::string keys;
    unsigned long long seq = 0;

    std::string zhiyi_identity;
    std::string zhiyi_context;
    bool calibrate = false;
    std::vector<std::string> zhiyi_candidates;
    std::vector<std::string> zhiyi_syllables;

    {
      std::unique_lock<std::mutex> lock(m_impl->mutex);
      m_impl->cv.wait(lock, [this, run_zhiyi] {
        return m_impl->stopping ||
               (run_zhiyi ? m_impl->zhiyi_request_seq != m_impl->zhiyi_done_seq
                          : m_impl->request_seq != m_impl->done_seq);
      });
      if (m_impl->stopping)
        return;

      if (run_zhiyi) {
        seq = m_impl->zhiyi_request_seq;
        key = m_impl->zhiyi_request_key;
        const auto deadline =
            m_impl->zhiyi_request_time + std::chrono::milliseconds(
                m_impl->config.zhiyi_debounce_ms);
        bool interrupted =
            m_impl->cv.wait_until(lock, deadline, [this, seq] {
              return m_impl->stopping || m_impl->zhiyi_request_seq != seq;
            });
        if (m_impl->stopping)
          return;
        if (interrupted)
          continue;

        m_impl->zhiyi_done_seq = seq;
        zhiyi_identity = m_impl->zhiyi_request_identity;
        zhiyi_context = m_impl->zhiyi_request_context;
        calibrate = m_impl->zhiyi_request_calibrate;
        keys = m_impl->zhiyi_request_keys;
        zhiyi_candidates = m_impl->zhiyi_request_candidates;
        zhiyi_syllables = m_impl->zhiyi_request_syllables;
      } else {
        seq = m_impl->request_seq;
        key = m_impl->request_key;
        keys = m_impl->request_keys;
        correction = m_impl->request_correction;
        context = m_impl->request_context;
        mode = m_impl->request_mode;
        preferred = m_impl->request_preference;
        prefix_match = m_impl->request_prefix;
        const auto delay = mode >= 0 ? m_impl->config.mixed_delay :
            correction ? m_impl->config.correction_delay : debounce;
        const auto deadline = m_impl->request_time + std::chrono::milliseconds(delay);
        bool interrupted =
            m_impl->cv.wait_until(lock, deadline, [this, seq] {
              return m_impl->stopping || m_impl->request_seq != seq;
            });
        if (m_impl->stopping)
          return;
        if (interrupted)
          continue;

        m_impl->done_seq = seq;
      }
      lock.unlock();

      if (run_zhiyi) {
        std::vector<const char*> cand_ptrs;
        std::vector<const char*> syl_ptrs;
        cand_ptrs.reserve(zhiyi_candidates.size());
        syl_ptrs.reserve(zhiyi_candidates.size());
        for (size_t i = 0; i < zhiyi_candidates.size(); ++i) {
          cand_ptrs.push_back(zhiyi_candidates[i].c_str());
          syl_ptrs.push_back(
              i < zhiyi_syllables.size() ? zhiyi_syllables[i].c_str() : "");
        }
        std::vector<double> scores(zhiyi_candidates.size(), 0.0);
        int ret = m_impl->zhiyi_score_candidates(
            m_impl->zhiyi_handle, zhiyi_context.c_str(), keys.c_str(),
            cand_ptrs.data(), syl_ptrs.data(),
            static_cast<int>(cand_ptrs.size()), scores.data());
        // Compare the same words in the same order with and without context.
        // This removes the model's default preference for one homophone.
        if (ret >= 0 && calibrate) {
          lock.lock();
          if (m_impl->stopping)
            return;
          if (m_impl->zhiyi_request_seq != seq)
            continue;
          lock.unlock();
          std::vector<double> baseline(scores.size());
          ret = m_impl->zhiyi_score_candidates(
              m_impl->zhiyi_handle, "", keys.c_str(), cand_ptrs.data(),
              syl_ptrs.data(), static_cast<int>(baseline.size()), baseline.data());
          if (ret >= 0)
            for (size_t i = 0; i < scores.size(); ++i)
              scores[i] -= baseline[i];
        }
        if (ret < 0)
          scores.clear();

        lock.lock();
        if (m_impl->stopping)
          return;
        if (m_impl->zhiyi_request_seq != seq)
          continue;

        Impl::ZhiyiStored result;
        result.identity = std::move(zhiyi_identity);
        result.scores = std::move(scores);
        result.seq = seq;
        m_impl->zhiyi_results[key] = std::move(result);
        lock.unlock();

        if (m_impl->ready)
          m_impl->ready(key, m_impl->ready_context);
      } else {
        std::vector<std::wstring> texts;
        std::wstring spelling;
        int position = 0;
        const auto& cfg = m_impl->config;
        const bool generate = mode < 0 || WorthAsking(keys, false);
        std::vector<std::wstring> completions;
        if (mode >= 0) {
          char buffer[2048] = {};
          int rank = m_impl->mixed_predict(
              cfg.mixed_context ? m_impl->trigram_handle : nullptr, keys.c_str(),
              cfg.mixed_context ? context.c_str() : "", mode, cfg.mixed_flags,
              cfg.mixed_min, cfg.mixed_limit, buffer, sizeof(buffer));
          if (rank > 0) {
            position = rank == 4 ? (mode == 0 ? 3 : 2) : rank;
            std::istringstream lines(buffer);
            std::string item;
            while (std::getline(lines, item) && int(texts.size()) < cfg.mixed_limit)
              if (!item.empty())
                texts.push_back(UTF8toUTF16(item.c_str()));
          }
          // A learned prefix is a completion, never an exact spelling.
          if (prefix_match && (rank == 0 || rank == 4)) {
            auto choice = UTF8toUTF16(preferred.c_str());
            texts.erase(std::remove(texts.begin(), texts.end(), choice), texts.end());
            texts.insert(texts.begin(), choice);
            if (int(texts.size()) > cfg.mixed_limit)
              texts.resize(cfg.mixed_limit);
            position = mode == 0 ? 3 : 2;
            rank = 4;
          }
          if ((rank == 4 && (correction || generate)) ||
              (correction && !cfg.protect_english)) {
            completions.swap(texts);
            position = 0;
          }
          if (!prefix_match && !preferred.empty()) {
            auto choice = UTF8toUTF16(preferred.c_str());
            texts.erase(std::remove(texts.begin(), texts.end(), choice), texts.end());
            texts.insert(texts.begin(), choice);
            if (int(texts.size()) > cfg.mixed_limit)
              texts.resize(cfg.mixed_limit);
            position = mode == 0 ? 3 : 1;
          }
          if (texts.empty()) {
            position = 0;
            // A quick vocabulary lookup must not advance neural inference.
            if (correction || generate) {
              lock.lock();
              auto due = m_impl->request_time + std::chrono::milliseconds(
                  correction ? cfg.correction_delay : debounce);
              if (m_impl->cv.wait_until(lock, due, [this, seq] {
                    return m_impl->stopping || m_impl->request_seq != seq;
                  }))
                continue;
              lock.unlock();
            }
          }
        }
        if (texts.empty() && correction) {
          CorrectionCandidate* hits = nullptr;
          int count = m_impl->correct(m_impl->handle, m_impl->trigram_handle,
                                      context.c_str(), keys.c_str(), 1, &hits);
          if (count > 0 && hits) {
            texts.push_back(UTF8toUTF16(hits->text));
            spelling = UTF8toUTF16(hits->corrected_keys);
            m_impl->free_correction(hits, count);
          }
        }
        P2cCandidate* cands = nullptr;
        int n = texts.empty() && generate && m_impl->handle &&
                (!correction || (int)keys.size() >= cfg.min_keys)
                    ? m_impl->convert(m_impl->handle, keys.c_str(), beam,
                                m_impl->config.max_chars, &cands) : 0;
        if (n > 0 && cands) {
          texts.reserve(n);
          for (int i = 0; i < n; ++i) {
            if (cands[i].text)
              texts.push_back(UTF8toUTF16(cands[i].text));
          }
          m_impl->free_candidates(cands, n);
        }

        if (texts.empty() && !completions.empty()) {
          texts.swap(completions);
          position = mode == 0 ? 3 : 2;
        }

        // 算完才发现又敲了新键，结果直接丢，避免把过期的句子给出去
        lock.lock();
        if (m_impl->stopping)
          return;
        if (m_impl->request_seq != seq)
          continue;

        Impl::Stored result;
        result.keys = keys;
        result.texts = std::move(texts);
        result.spelling = std::move(spelling);
        result.mixed_position = position;
        result.seq = seq;
        m_impl->results[key] = std::move(result);
        lock.unlock();

        if (m_impl->ready)
          m_impl->ready(key, m_impl->ready_context);
      }
    }
  }
}

}  // namespace weasel
