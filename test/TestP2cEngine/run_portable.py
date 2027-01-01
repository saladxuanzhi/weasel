"""Test the production worker with fake Win32 loading and a delayed C ABI model.

Run on Linux: python3 test/TestP2cEngine/run_portable.py
This checks cancellation/result handling, not Windows DLL or TSF behavior.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
shim = r'''
#pragma once
#include <cstdint>
#include <string>
#include <cwchar>
#include <type_traits>
#define __cdecl
#define CP_UTF8 65001
using HMODULE = void*;
using FARPROC = void(*)();
HMODULE LoadLibraryW(const wchar_t*);
FARPROC GetProcAddress(HMODULE, const char*);
inline unsigned long GetLastError() { return 0; }
inline void FreeLibrary(HMODULE) {}
inline int WideCharToMultiByte(int,int,const wchar_t* s,int n,char* out,int,void*,void*) {
  if(out) for(int i=0;i<n;++i) out[i]=static_cast<char>(s[i]);
  return n;
}
inline int MultiByteToWideChar(int,int,const char* s,int n,wchar_t* out,int) {
  if(n<0) n=static_cast<int>(std::char_traits<char>::length(s))+1;
  if(out) for(int i=0;i<n;++i) out[i]=s[i];
  return n;
}
'''
test = r'''
#include "shim.h"
#include "P2cEngine.h"
#include "P2cCandidateIndex.h"
#include "P2cChoiceMemory.h"
#include "P2cComposition.h"
#include "RerankFilter.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
using namespace std::chrono_literals;
struct Candidate { char* text; double score; };
std::atomic<int> entered{0}, notified{0};
std::atomic<int> zhiyi_entered{0};
std::atomic<bool> hold_generation{false};
bool g_export_optional = true;
bool g_fail_p2c_load = false;
void* load(const char*) { return g_fail_p2c_load ? nullptr : reinterpret_cast<void*>(1); }
void release(void*) {}
const char* error() { return "mock error"; }
int convert(void*, const char* keys, int, int, Candidate** out) {
  ++entered;
  while (hold_generation.load()) std::this_thread::sleep_for(1ms);
  std::this_thread::sleep_for(60ms);
  if(std::strcmp(keys,"empty")==0) return 0;
  if(std::strcmp(keys,"error")==0) return -1;
  *out = new Candidate[1];
  (*out)[0].text = new char[std::strlen(keys)+1];
  std::strcpy((*out)[0].text,keys);
  return 1;
}
void freeCandidates(Candidate* c,int) { delete[] c[0].text; delete[] c; }
int p2cScore(void*, const char* keys, const char* const* texts, int count, double* out_scores) {
  if (std::strcmp(keys, "err") == 0) return -1;
  for (int i = 0; i < count; ++i)
    out_scores[i] = -static_cast<double>(std::strlen(texts[i]) + i);
  return 0;
}
void* trigramLoad(const char* path) {
  return (path && std::strcmp(path, "bad_tri") == 0) ? nullptr : reinterpret_cast<void*>(2);
}
void trigramFree(void*) {}
int trigramScore(void*, const char* ctx, const char* const* cands, int count, double* out_scores) {
  if (std::strcmp(ctx, "err") == 0) return -1;
  for (int i = 0; i < count; ++i)
    out_scores[i] = std::strcmp(cands[i], "best") == 0 ? 1.5 : -0.5 * static_cast<double>(i);
  return 0;
}
int trigramLastWord(void*, const char*, char* out_buf, int out_cap) {
  if (out_buf && out_cap > 0) out_buf[0] = '\0';
  return 0;
}
void* zhiyiLoad(const char* dir) {
  return (dir && std::strcmp(dir, "bad_zhiyi") == 0) ? nullptr : reinterpret_cast<void*>(3);
}
void zhiyiFree(void*) {}
int zhiyiScore(void*, const char* ctx, const char* keys, const char* const* cands,
               const char* const* syls, int count, double* out_scores) {
  ++zhiyi_entered;
  std::this_thread::sleep_for(60ms);
  if (std::strcmp(keys, "error") == 0) return -1;
  (void)ctx;
  for (int i = 0; i < count; ++i) {
    double base = std::strcmp(cands[i], "target") == 0 ? 2.5 : -1.0;
    if (syls && syls[i] && std::strlen(syls[i]) > 0) base += 0.25;
    out_scores[i] = base - 0.1 * static_cast<double>(i);
  }
  return 0;
}
int predict(void*,const char* raw,const char*,int mode,int,int,int,char* out,int) {
  if(!std::strcmp(raw,"weti")) {
    std::strcpy(out,"wetting");
    return 4;
  }
  if(std::strcmp(raw,"python") && std::strcmp(raw,"pyt")) return 0;
  std::strcpy(out,"Python\nPyTorch");
  return mode==0?3:1;
}
struct Correction { char* text; char* spelling; double score; };
int needs(const char* keys) { return !std::strcmp(keys,"weti"); }
int correct(void*,void*,const char* context,const char* raw,int,Correction** out) {
  assert(needs(raw) && !std::strcmp(context,"before"));
  static char text[] = "answer", spelling[] = "wen'ti";
  *out = new Correction{text,spelling,0};
  return 1;
}
void freeCorrection(Correction* hit,int count) { assert(count==1); delete hit; }
HMODULE LoadLibraryW(const wchar_t*) { return reinterpret_cast<void*>(1); }
FARPROC GetProcAddress(HMODULE,const char* name) {
  if(!std::strcmp(name,"p2c_load")) return reinterpret_cast<FARPROC>(load);
  if(!std::strcmp(name,"p2c_free")) return reinterpret_cast<FARPROC>(release);
  if(!std::strcmp(name,"p2c_last_error")) return reinterpret_cast<FARPROC>(error);
  if(!std::strcmp(name,"p2c_convert")) return reinterpret_cast<FARPROC>(convert);
  if(!std::strcmp(name,"p2c_candidates_free")) return reinterpret_cast<FARPROC>(freeCandidates);
  if(!g_export_optional) return nullptr;
  if(!std::strcmp(name,"mixed_predict")) return reinterpret_cast<FARPROC>(predict);
  if(!std::strcmp(name,"p2c_needs_correction")) return reinterpret_cast<FARPROC>(needs);
  if(!std::strcmp(name,"p2c_correct")) return reinterpret_cast<FARPROC>(correct);
  if(!std::strcmp(name,"p2c_correction_free")) return reinterpret_cast<FARPROC>(freeCorrection);
  if(!std::strcmp(name,"p2c_score")) return reinterpret_cast<FARPROC>(p2cScore);
  if(!std::strcmp(name,"trigram_load")) return reinterpret_cast<FARPROC>(trigramLoad);
  if(!std::strcmp(name,"trigram_free")) return reinterpret_cast<FARPROC>(trigramFree);
  if(!std::strcmp(name,"trigram_score_candidates")) return reinterpret_cast<FARPROC>(trigramScore);
  if(!std::strcmp(name,"trigram_last_word")) return reinterpret_cast<FARPROC>(trigramLastWord);
  if(!std::strcmp(name,"zhiyi_load")) return reinterpret_cast<FARPROC>(zhiyiLoad);
  if(!std::strcmp(name,"zhiyi_free")) return reinterpret_cast<FARPROC>(zhiyiFree);
  if(!std::strcmp(name,"zhiyi_score_candidates")) return reinterpret_cast<FARPROC>(zhiyiScore);
  return nullptr;
}
template<class F> void waitFor(F predicate) {
  auto until=std::chrono::steady_clock::now()+2s;
  while(!predicate()) {
    assert(std::chrono::steady_clock::now()<until);
    std::this_thread::sleep_for(1ms);
  }
}
int main(int argc, char** argv) {
  assert(argc >= 2);
  const std::filesystem::path temp_dir(argv[1]);
  weasel::P2cComposition snapshot;
  assert(weasel::P2cReadComposition("jintiantianqihenhao", "jin tian tian qi hen hao",
                                   0, std::string("jintiantianqihenhao").size(), &snapshot));
  assert(snapshot.prefix.empty() && snapshot.keys=="jintiantianqihenhao");
  const std::string confirmed="第二种情况尤其值得";
  const std::string raw="dierzhongqingkuangyouqizhidecha";
  assert(weasel::P2cReadComposition(raw, confirmed+"cha", confirmed.size(),
                                   raw.size(), &snapshot));
  assert(snapshot.prefix==confirmed && snapshot.keys=="cha");
  assert(weasel::P2cReadComposition(raw, confirmed+"cha\xe2\x80\xb8", confirmed.size(),
                                   raw.size(), &snapshot));
  auto old=snapshot.identity;
  const std::string changed="第二种情况尤其值的";
  assert(weasel::P2cReadComposition(raw, changed+"cha", changed.size(),
                                   raw.size(), &snapshot));
  assert(snapshot.identity!=old);  // Same suffix, newly selected prefix.
  assert(!weasel::P2cReadComposition(raw, confirmed+"cha", confirmed.size(),
                                    raw.size()-1, &snapshot));
  assert(!weasel::P2cReadComposition(raw, confirmed+"xie", confirmed.size(),
                                    raw.size(), &snapshot));
  assert(!weasel::P2cReadComposition(raw, confirmed, confirmed.size(),
                                    raw.size(), &snapshot));
  assert(weasel::P2cReadComposition("xi'an", "xi an", 0, 5, &snapshot));
  // Default view: dictionary first, generated second, remaining dictionary items.
  assert(weasel::P2cLibrimeIndex(0,1)==0);
  assert(weasel::P2cLibrimeIndex(1,1)==-1);
  assert(weasel::P2cLibrimeIndex(2,1)==1);
  // Opt-in generated-first view must also select the displayed item.
  assert(weasel::P2cLibrimeIndex(0,0)==-1);
  assert(weasel::P2cLibrimeIndex(1,0)==0);
  // Explicit position=3 (0-based generated=2): visual 0,1 before generated, 3+ after.
  assert(weasel::P2cLibrimeIndex(0,2)==0);
  assert(weasel::P2cLibrimeIndex(1,2)==1);
  assert(weasel::P2cLibrimeIndex(2,2)==-1);
  assert(weasel::P2cLibrimeIndex(3,2)==2);
  assert(weasel::P2cLibrimeIndex(4,2)==3);
  for(int position=0;position<=2;++position)
    for(int visual=position+1;visual<11;++visual)
      assert(weasel::P2cLibrimeIndex(visual,position)==visual-1);

  // Explicit 1-based position vs fallback prefer_generated / learned_count.
  assert(weasel::P2cGeneratedIndex(0, false, 0, 6) == 1);
  assert(weasel::P2cGeneratedIndex(0, true, 0, 6) == 0);
  assert(weasel::P2cGeneratedIndex(0, false, 2, 6) == 0);
  assert(weasel::P2cGeneratedIndex(1, false, 0, 6) == 0);
  assert(weasel::P2cGeneratedIndex(2, true, 5, 6) == 1);
  assert(weasel::P2cGeneratedIndex(3, false, 0, 6) == 2);
  assert(weasel::P2cGeneratedIndex(10, false, 0, 6) == 6);
  weasel::P2cEngine engine;
  weasel::P2cEngine::Config config;
  config.dll_path=L"fake"; config.model_path=L"fake"; config.debounce_ms=1;
  engine.SetReadyCallback([](uintptr_t,void*){++notified;},nullptr);
  assert(engine.Start(config));
  engine.Request(1,"same"); waitFor([]{return entered==1;});
  engine.Clear(1);
  std::this_thread::sleep_for(90ms);
  assert(!engine.Result(1,"same",nullptr) && notified==0);
  engine.Request(1,"same"); waitFor([]{return notified==1;});
  assert(engine.Result(1,"same",nullptr));
  engine.ClearAll();
  assert(!engine.Result(1,"same",nullptr));
  engine.Request(1,"old"); waitFor([]{return entered==3;});
  engine.Request(1,"new"); waitFor([]{return notified==2;});
  assert(!engine.Result(1,"old",nullptr));
  assert(engine.Result(1,"new",nullptr));
  engine.Request(1,"empty"); waitFor([]{return notified==3;});
  std::vector<std::wstring> texts;
  assert(engine.Result(1,"empty",&texts) && texts.empty());
  engine.Request(1,"error"); waitFor([]{return notified==4;});
  assert(engine.Result(1,"error",&texts) && texts.empty());
  engine.Stop();
  assert(!engine.available());
  assert(!engine.trigram_available());
  assert(!engine.zhiyi_available());

  {
    weasel::P2cEngine correction;
    auto cfg=config;
    cfg.correction=true;
    cfg.correction_delay=1;
    assert(correction.Start(cfg));
    assert(correction.WorthAsking("weti") && !correction.WorthAsking("weti",false));
    assert(!correction.WorthAsking("nihao"));
    correction.Request(10,"weti",true,"before");
    std::wstring spelling;
    waitFor([&]{return correction.Result(10,"weti",&texts,&spelling);});
    assert(texts.size()==1 && texts.front()==L"answer" && spelling==L"wen'ti");
    correction.Clear(10);
    assert(!correction.Result(10,"weti",nullptr));
  }
  {
    weasel::P2cEngine mix;
    auto cfg=config;
    cfg.mixed=true;
    cfg.mixed_delay=1;
    cfg.correction=true;
    cfg.correction_delay=1;
    assert(mix.Start(cfg));
    int position=0;
    assert(mix.CanMix("GitHub") && !mix.CanMix("ni'hao"));
    mix.Request(4,"weti",true,"before",1);
    waitFor([&]{return mix.Result(4,"weti",&texts,nullptr,&position);});
    assert(!position && texts.front()==L"answer");
    mix.Request(4,"python",false,"",0);
    waitFor([&]{return mix.Result(4,"python",&texts,nullptr,&position);});
    assert(position==3 && texts.size()==2 && texts[0]==L"Python");
    mix.Request(6,"python",false,"",1,"Pythonic",true);
    waitFor([&]{return mix.Result(6,"python",&texts,nullptr,&position);});
    assert(position==1 && texts.front()==L"Python");
    mix.Request(7,"myp",false,"",1,"MyProject",true);
    waitFor([&]{return mix.Result(7,"myp",&texts,nullptr,&position);});
    assert(position==2 && texts.front()==L"MyProject");
    mix.Request(4,"pyt",false,"",2,"PyTorch");
    waitFor([&]{return mix.Result(4,"pyt",&texts,nullptr,&position);});
    assert(position==1 && texts.size()==2 && texts.front()==L"PyTorch");
    mix.Request(4,"nihao",false,"",1);
    waitFor([&]{return mix.Result(4,"nihao",&texts,nullptr,&position);});
    assert(texts.empty() && !position);
    mix.Request(4,"zhongguorenmin",false,"",1);
    waitFor([&]{return mix.Result(4,"zhongguorenmin",&texts,nullptr,&position);});
    assert(texts.front()==L"zhongguorenmin" && !position);
    mix.Stop();
    cfg.model_path.clear();
    assert(mix.Start(cfg) && !mix.available() && mix.mixed_available());
    mix.Request(5,"python",false,"",2);
    waitFor([&]{return mix.Result(5,"python",&texts,nullptr,&position);});
    assert(position==1 && texts.front()==L"Python");
  }
  // Backward compatibility: optional exports missing still allows P2C Start.
  {
    g_export_optional = false;
    weasel::P2cEngine compat;
    weasel::P2cEngine::Config ccfg;
    ccfg.dll_path = L"fake"; ccfg.model_path = L"fake";
    ccfg.trigram_model_path = L"fake_tri"; ccfg.zhiyi_model_dir = L"fake_zhiyi";
    ccfg.correction=true;
    ccfg.mixed=true;
    assert(compat.Start(ccfg));
    assert(!compat.WorthAsking("weti") && !compat.CanMix("python"));
    assert(compat.available());
    assert(!compat.trigram_available());
    assert(!compat.zhiyi_available());
    std::vector<double> scores;
    assert(!compat.ScoreP2c("abc", {"甲"}, &scores));
    assert(!compat.ScoreTrigram("ctx", {"甲"}, &scores));
    compat.Stop();
    g_export_optional = true;
  }

  // Trigram-only and Zhiyi-only partial loading, plus p2c_load failure fallback.
  {
    weasel::P2cEngine tri_only;
    weasel::P2cEngine::Config tcfg;
    tcfg.dll_path = L"fake"; tcfg.trigram_model_path = L"tri.qjm";
    assert(tri_only.Start(tcfg));
    assert(!tri_only.available() && tri_only.trigram_available() && !tri_only.zhiyi_available());
    std::vector<double> scores;
    assert(tri_only.ScoreTrigram("今天", {"other", "best"}, &scores));
    assert(scores.size() == 2 && scores[1] > scores[0]);
    assert(!tri_only.ScoreTrigram("err", {"other", "best"}, &scores) && scores.empty());
    tri_only.Stop();

    g_fail_p2c_load = true;
    weasel::P2cEngine fail_all;
    weasel::P2cEngine::Config fcfg;
    fcfg.dll_path = L"fake"; fcfg.model_path = L"bad";
    assert(!fail_all.Start(fcfg));
    assert(!fail_all.error().empty());

    weasel::P2cEngine partial;
    fcfg.zhiyi_model_dir = L"zhiyi_dir";
    assert(partial.Start(fcfg));
    assert(!partial.available() && partial.zhiyi_available());
    partial.Stop();
    g_fail_p2c_load = false;
  }

  // Full engine: ScoreP2c, ScoreTrigram, async RequestZhiyi / ZhiyiResult.
  {
    notified = 0;
    zhiyi_entered = 0;
    weasel::P2cEngine full;
    weasel::P2cEngine::Config fcfg;
    fcfg.dll_path = L"fake";
    fcfg.model_path = L"fake_p2c";
    fcfg.trigram_model_path = L"fake_tri";
    fcfg.zhiyi_model_dir = L"fake_zhiyi";
    fcfg.debounce_ms = 1;
    full.SetReadyCallback([](uintptr_t, void*) { ++notified; }, nullptr);
    assert(full.Start(fcfg));
    assert(full.available() && full.trigram_available() && full.zhiyi_available());

    std::vector<double> scores;
    assert(full.ScoreP2c("jintian", {"今天", "今天天"}, &scores));
    assert(scores.size() == 2 && scores[0] > scores[1]);
    assert(!full.ScoreP2c("err", {"今天"}, &scores) && scores.empty());

    assert(full.ScoreTrigram("我在", {"家", "best"}, &scores));
    assert(scores.size() == 2 && scores[1] > scores[0]);

    // Zhiyi Clear cancels in-flight request.
    full.RequestZhiyi(1, "id_cancel", "我在", "jia", {"家", "target"}, {"jia", "jia"});
    waitFor([] { return zhiyi_entered == 1; });
    full.Clear(1);
    std::this_thread::sleep_for(90ms);
    assert(!full.ZhiyiResult(1, "id_cancel", &scores) && notified == 0);

    // Zhiyi completes and validates identity.
    full.RequestZhiyi(1, "id_ok", "我在", "jia", {"家", "target"}, {"jia", "jia"});
    waitFor([] { return notified == 1; });
    assert(!full.ZhiyiResult(1, "id_wrong", &scores));
    assert(full.ZhiyiResult(1, "id_ok", &scores) && scores.size() == 2);
    assert(scores[1] > scores[0]);

    // ClearAll clears Zhiyi results.
    full.ClearAll();
    assert(!full.ZhiyiResult(1, "id_ok", &scores));

    // Superseding: new Zhiyi request discards older in-flight request.
    full.RequestZhiyi(1, "id_old", "我在", "jia", {"家", "target"}, {"jia", "jia"});
    waitFor([] { return zhiyi_entered == 3; });
    full.RequestZhiyi(1, "id_new", "我在", "jia", {"target", "家"}, {"jia", "jia"});
    waitFor([] { return notified == 2; });
    assert(!full.ZhiyiResult(1, "id_old", &scores));
    assert(full.ZhiyiResult(1, "id_new", &scores) && scores.size() == 2);
    assert(scores[0] > scores[1]);

    // Error return from zhiyi_score_candidates completes with empty scores so polling stops.
    full.RequestZhiyi(1, "id_err", "我在", "error", {"家"}, {"jia"});
    waitFor([] { return notified == 3; });
    assert(full.ZhiyiResult(1, "id_err", &scores) && scores.empty());

    // A fixed word bias should cancel when comparing with the empty context.
    full.RequestZhiyi(1, "word", "表情", "fuhao", {"符号", "target"},
                      {"fu,hao", "fu,hao"}, true);
    waitFor([&]{ return full.ZhiyiResult(1, "word", &scores); });
    assert(scores.size() == 2 && scores[0] == 0 && scores[1] == 0);

    // An in-flight generation must not block a short contextual request.
    const int previous = entered.load();
    hold_generation = true;
    full.Request(1, "jintiantianqihenhao");
    waitFor([&]{ return entered.load() > previous; });
    full.RequestZhiyi(1, "single", "我们明天", "zai", {"在", "再"}, {"zai", "zai"});
    waitFor([&]{ return full.ZhiyiResult(1, "single", &scores); });
    assert(scores.size() == 2);
    hold_generation = false;
    full.Stop();
    assert(!full.available() && !full.trigram_available() && !full.zhiyi_available());
  }

  // Choice memory: record, reload, best selection, halving/eviction, forget, clear.
  {
    const std::filesystem::path tsv_path = temp_dir / "p2c_choices.tsv";
    weasel::P2cChoiceMemory mem(3);
    assert(!mem.Load(tsv_path.string()));
    mem.Record("jintian", "");
    mem.Record("jintian", std::string(129, 'x'));
    assert(mem.size() == 0);

    mem.Record("jintian", "今天");
    mem.Record("jintian", "今天");
    mem.Record("jintian", "锦天");
    std::string best_text;
    int best_count = 0;
    assert(mem.Best("jintian", &best_text, &best_count));
    assert(best_text == "今天" && best_count == 2);

    // Reload from disk via both UTF-8 string and wide-string paths.
    weasel::P2cChoiceMemory reloaded(3);
    assert(reloaded.Load(tsv_path.string()));
    assert(reloaded.Best("jintian", &best_text, &best_count));
    assert(best_text == "今天" && best_count == 2);

    weasel::P2cChoiceMemory reloaded_w(3);
    assert(reloaded_w.Load(tsv_path.wstring()));
    assert(reloaded_w.Best("jintian", &best_text, &best_count));
    assert(best_text == "今天" && best_count == 2);

    // Exceed max_entries=3: counts halve and <=0 entries are pruned.
    mem.Record("mingtian", "明天");
    assert(mem.size() == 3);
    mem.Record("houtian", "后天");
    // Before prune: 今天=2, 锦天=1, 明天=1, 后天=1 -> halved: 今天=1, others=0 (pruned).
    assert(mem.size() == 1);
    assert(mem.Best("jintian", &best_text, &best_count));
    assert(best_text == "今天" && best_count == 1);
    assert(!mem.Best("mingtian", &best_text, &best_count));
    assert(!mem.Best("houtian", &best_text, &best_count));

    // Forget removes the persisted entry.
    assert(mem.Forget("jintian", "今天"));
    assert(!mem.Forget("jintian", "今天"));
    assert(mem.size() == 0);
    weasel::P2cChoiceMemory after_forget(3);
    assert(after_forget.Load(tsv_path.string()));
    assert(!after_forget.Best("jintian", &best_text, &best_count));

    // Tie-break by most recent UTC day on reload.
    {
      std::ofstream out(tsv_path, std::ios::binary | std::ios::trunc);
      out << "tongyin\t旧词\t3\t19000\n"
          << "tongyin\t新词\t3\t20000\n";
    }
    weasel::P2cChoiceMemory tie_mem;
    assert(tie_mem.Load(tsv_path.string()));
    assert(tie_mem.Best("tongyin", &best_text, &best_count));
    assert(best_text == "新词" && best_count == 3);
    tie_mem.Clear();
    assert(tie_mem.size() == 0);
    weasel::P2cChoiceMemory after_clear;
    assert(after_clear.Load(tsv_path.string()));
    assert(after_clear.size() == 0);
  }

  // RerankFilter: reject short partial-span overtaking and English/non-Chinese inputs.
  {
    weasel::RerankPreedit rp;
    assert(weasel::ParseRerankPreedit("wu xin guan shang", &rp));
    assert(rp.keys == "wuxinguanshang" && rp.syllables.size() == 4);

    assert(weasel::ParseRerankPreedit("xi'an\xe2\x80\xb8", &rp));
    assert(rp.keys == "xian" && rp.syllables.size() == 2);

    assert(!weasel::ParseRerankPreedit("", &rp));
    assert(!weasel::ParseRerankPreedit("GitHub", &rp));
    assert(!weasel::ParseRerankPreedit("v1", &rp));
    assert(!weasel::ParseRerankPreedit("python3", &rp));
    assert(!weasel::ParseRerankPreedit("foo_bar", &rp));
    assert(!weasel::ParseRerankPreedit("configuration", &rp));

    // Only one 4-char full-span candidate -> returns empty (2-char "无心" never overtakes).
    assert(weasel::SelectRerankCandidates(
               {"无心观赏", "无心", "无信", "误信"}, 4)
               .empty());

    // Mixed candidates: only full-span pure Chinese indices {0, 2} participate.
    auto sel = weasel::SelectRerankCandidates(
        {"中国", "zhongguo", "忠国", "中", "钟"}, 2);
    assert(sel == (std::vector<size_t>{0, 2}));

    // A contextual single can overturn a modest default-rank bias.
    assert(weasel::ContextScore(-0.87, 0, 0, 1, true, false) <
           weasel::ContextScore(0, 1.38, 1, 1, true, false));
    assert(weasel::RankPrior(0, 1, true, true, true) >
           weasel::RankPrior(0, 1, true, false, true));
    assert(weasel::RankPrior(1, 1, false, false, true) <
           weasel::RankPrior(1, 1, true, false, true));
    assert(weasel::VisibleOrder(4, {0, 2, 3, 12}, {3, 1, 0, 2}) ==
           (std::vector<size_t>{12, 2, 1, 0, 3}));
    assert(weasel::VisibleOrder(4, {0, 2, 3, 12}, {1, 3, 0, 2}) ==
           (std::vector<size_t>{2, 1, 0, 3}));
    // Single-syllable pure Chinese candidates.
    auto sel1 = weasel::SelectRerankCandidates(
        {"去", "区", "取", "曲"}, 1);
    assert(sel1 == (std::vector<size_t>{0, 1, 2, 3}));

    // Keep a leading English candidate in place, including cross-page wins.
    assert(weasel::SelectRerankCandidates({"hello", "喝了", "河洛"}, 2) ==
           (std::vector<size_t>{1, 2}));
    assert(weasel::VisibleOrder(3, {1, 2, 9}, {2, 0, 1}) ==
           (std::vector<size_t>{0, 9, 1, 2}));
    assert(weasel::VisibleOrder(2, {3, 4}, {1, 0}) ==
           (std::vector<size_t>{0, 1}));
    assert(weasel::SelectRerankCandidates(
               {"hello", "喝了", "河洛"}, 1)
               .empty());

    // Emoji filtered out from pure Chinese selection.
    auto sel_emoji = weasel::SelectRerankCandidates(
        {"今天", "今日", "\xf0\x9f\x98\x84"}, 2);
    assert(sel_emoji == (std::vector<size_t>{0, 1}));

    // Partial-selection takeover: accept any length of pure Chinese candidates.
    auto sel_any = weasel::SelectRerankCandidatesAnyLength(
        {"观赏眼前", "观赏", "关上", "观"});
    assert(sel_any == (std::vector<size_t>{0, 1, 2, 3}));

    auto sel_any_mix = weasel::SelectRerankCandidatesAnyLength(
        {"明天一起去", "tomorrow", "明天", "\xf0\x9f\x98\x84", "明"});
    assert(sel_any_mix == (std::vector<size_t>{0, 2, 4}));

    assert(weasel::SelectRerankCandidatesAnyLength(
               {"hello", "喝了", "河洛"})
               .empty());
    assert(weasel::SelectRerankCandidatesAnyLength(
               {"明天", "hello"})
               .empty());
  }

  std::cout<<"P2cEngine worker: all tests passed\n";
}
'''
with tempfile.TemporaryDirectory(prefix="weasel-worker-") as directory:
    path = Path(directory)
    (path / "shim.h").write_text(shim)
    source = (root / "RimeWithWeasel/P2cEngine.cpp").read_text()
    (path / "engine.cpp").write_text(source.replace('#include "stdafx.h"', '#include "shim.h"'))
    (path / "test.cpp").write_text(test)
    subprocess.run(["g++", "-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "include"), str(path / "engine.cpp"),
                    str(path / "test.cpp"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test"), str(path)], check=True)
