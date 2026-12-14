// pk_grammar: Project Key's sentence model as Rime's grammar, inside the beam search.
//
// A schema picks it with `grammar/component: pk_grammar` (patches/librime-grammar-batch.patch; pk_rerank.yaml
// does), and turns it on with `pk_rerank/mode: beam-search`: for rescore it returns the inner grammar itself. It wraps
// the grammar component `pk_grammar/inner` names ("ck_grammar" by default, ChiaKey's word bigram in place of octagram,
// falling back to octagram when bigrams.ckb is absent) and scores each word as
//
//   inner_weight × inner grammar's score + weight × ln P(word | the text before and the line so far) + word_penalty
//
// where P comes from the model, the end of the sentence included when the word ends the input. Words the model
// cannot read (a character outside its vocabulary) get `unknown` in place of weight × ln P. Unless `exact`, only a
// word's first character is read after the line; the rest of it after the word alone (pk_extend).
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rime/common.h>
#include <rime/component.h>
#include <rime/config.h>
#include <rime/deployer.h>
#include <rime/gear/grammar.h>
#include <rime/registry.h>
#include <rime/service.h>
#include <rime_api.h>

#include "pksentence.h"

// At the key, a front end that refines after it (pk_rerank's async, patches/fcitx5-rime-async-refine.patch) wants the
// beam fast: the inner grammar's score alone, as rescore's beam. The refine then composes again with the model. Rime
// hands a grammar its config only, not the session, so pk_rerank sets this through its Lua module (which finds it with
// dlsym): the front end composes one session at a time, on one thread.
static std::atomic<bool> g_fast{false};
#if defined(_WIN32)
#define PK_GRAMMAR_EXPORT  // no front end refines after the key there; pksentence's Lua module does not look it up
#else
#define PK_GRAMMAR_EXPORT __attribute__((visibility("default")))
#endif
extern "C" PK_GRAMMAR_EXPORT void pk_grammar_set_fast(int fast) { g_fast = fast != 0; }

namespace rime {
namespace {

constexpr double kLn10 = 2.302585092994046;

// One model per file, shared by every schema and session of the process.
std::shared_ptr<pk_model> OpenModel(const std::string& file) {
  static std::mutex lock;
  static std::map<std::string, std::weak_ptr<pk_model>> models;
  std::lock_guard<std::mutex> guard(lock);
  if (auto model = models[file].lock()) return model;
  char error[512] = {0};
  pk_model* raw = pk_open(file.c_str(), error, sizeof error);
  if (!raw) {
    LOG(ERROR) << "pk_grammar: " << error;
    return nullptr;
  }
  std::shared_ptr<pk_model> model(raw, pk_free);
  models[file] = model;
  LOG(INFO) << "pk_grammar: loaded " << file;
  return model;
}

// `name` in the user data directory, else in the shared one.
std::string FindData(const std::string& name) {
  const std::filesystem::path given(name);
  if (given.is_absolute()) return name;
  const Deployer& deployer = Service::instance().deployer();
  for (const auto& dir : {deployer.user_data_dir, deployer.shared_data_dir}) {
    std::error_code ec;
    const auto candidate = std::filesystem::path(dir) / given;
    if (std::filesystem::exists(candidate, ec)) return candidate.string();
  }
  return {};
}

struct Settings {
  double weight = 1.0;
  double inner_weight = 1.0;
  double word_penalty = 0.0;
  double unknown = -30.0;
  bool exact = false;  // PK_EXTEND_EXACT: each word read whole after its line, a model step per character
};

class PkGrammar : public Grammar {
 public:
  PkGrammar(the<Grammar> inner, std::shared_ptr<pk_model> model, const Settings& settings)
      : inner_(std::move(inner)), model_(std::move(model)), settings_(settings) {}

  // A word alone (ContextualTranslation): the context is all the text before it.
  double Query(const string& context, const string& word, bool is_rear) override {
    const string empty;
    vector<Request> requests{{&context, &context, &empty, &word, is_rear, 0.0}};
    QueryBatch(requests);
    return requests[0].score;
  }

  void QueryBatch(vector<Request>& requests) override {
    const bool fast = g_fast;
    if (inner_ && (fast || settings_.inner_weight != 0)) {
      inner_->QueryBatch(requests);
    } else {
      for (auto& request : requests) request.score = 0.0;
    }
    if (fast) return;  // the inner grammar's score as it is
    // Requests of one line come together and share their history: build each string once, all of them before
    // any extension points into them.
    vector<string> histories;
    vector<size_t> history_of(requests.size());
    const string* last_line = nullptr;
    const string* last_preceding = nullptr;
    for (size_t i = 0; i < requests.size(); i++) {
      const auto& request = requests[i];
      if (histories.empty() || request.line_text != last_line || request.preceding_text != last_preceding) {
        histories.push_back(*request.preceding_text + *request.line_text);
        last_line = request.line_text;
        last_preceding = request.preceding_text;
      }
      history_of[i] = histories.size() - 1;
    }
    vector<pk_extension> extensions;
    extensions.reserve(requests.size());
    for (size_t i = 0; i < requests.size(); i++) {
      extensions.push_back({histories[history_of[i]].c_str(), requests[i].word->c_str(),
                            requests[i].is_rear ? 1 : 0, 0.0});
    }
    const bool scored = pk_extend(model_.get(), extensions.data(), extensions.size(),
                                   settings_.exact ? PK_EXTEND_EXACT : 0) >= 0;
    for (size_t i = 0; i < requests.size(); i++) {
      const double log10p = scored ? extensions[i].log10p : std::nan("");
      requests[i].score = settings_.inner_weight * requests[i].score + settings_.word_penalty +
                          (std::isnan(log10p) ? settings_.unknown : settings_.weight * kLn10 * log10p);
    }
  }

 private:
  the<Grammar> inner_;
  std::shared_ptr<pk_model> model_;
  Settings settings_;
};

class PkGrammarComponent : public Grammar::Component {
 public:
  Grammar* Create(Config* config) override {
    string inner_name = "ck_grammar", model_name = "pk/sentence.bin", mode = "beam-search";
    Settings settings;
    bool async = true;
    if (config) {
      config->GetString("pk_rerank/mode", &mode);
      config->GetString("pk_grammar/inner", &inner_name);
      config->GetString("pk_grammar/model", &model_name);
      config->GetDouble("pk_grammar/weight", &settings.weight);
      config->GetDouble("pk_grammar/inner_weight", &settings.inner_weight);
      config->GetDouble("pk_grammar/word_penalty", &settings.word_penalty);
      config->GetDouble("pk_grammar/unknown", &settings.unknown);
      config->GetBool("pk_grammar/exact", &settings.exact);
      config->GetBool("pk_rerank/async", &async);
    }
    auto make_inner = [&]() -> Grammar* {
      if (inner_name.empty() || inner_name == "pk_grammar") return nullptr;
      auto* component = Grammar::Require(inner_name);
      return component ? component->Create(config) : nullptr;
    };
    if (mode != "beam-search") return make_inner();  // rescore: Rime's own grammar, untouched
    const std::string file = FindData(model_name);
    std::shared_ptr<pk_model> model = file.empty() ? nullptr : OpenModel(file);
    if (!model) {
      // Without the model, the inner grammar alone, as if pk_grammar were not chosen.
      LOG(ERROR) << "pk_grammar: no model " << model_name << "; using " << inner_name << " alone";
      return make_inner();
    }
    // inner_weight 0 and no async: the inner grammar is not asked at all. With async it is the fast pass's grammar.
    the<Grammar> inner(settings.inner_weight != 0 || async ? make_inner() : nullptr);
    return new PkGrammar(std::move(inner), std::move(model), settings);
  }
};

}  // namespace
}  // namespace rime

namespace rime {
Grammar::Component* NewSjGrammarComponent();  // sj_grammar.cc
Grammar::Component* NewCkGrammarComponent();  // ck_grammar.cc
}

static void rime_pkgrammar_initialize() {
  LOG(INFO) << "registering components from module 'pkgrammar'.";
  rime::Registry::instance().Register("pk_grammar", new rime::PkGrammarComponent);
  rime::Registry::instance().Register("sj_grammar", rime::NewSjGrammarComponent());
  rime::Registry::instance().Register("ck_grammar", rime::NewCkGrammarComponent());
}

static void rime_pkgrammar_finalize() {}

RIME_REGISTER_MODULE(pkgrammar)
