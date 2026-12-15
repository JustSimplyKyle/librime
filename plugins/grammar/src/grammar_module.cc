// librime-grammar: word-bigram grammar components (`ck_grammar`, `sj_grammar`) registered directly
// as librime's standard `"grammar"` component — no librime source patch required.
//
// Reads `grammar/component` from the schema config (default `"ck_grammar"`):
//   ck_grammar  千秋 (ChiaKey-Lexicon-V2) word bigram (ck/bigrams.ckb + ck/unigrams.f32)
//   sj_grammar  善解 (BopoMola) word bigram (sj/bigram.sjlm)
//   none        no grammar (unigram dictionary weights only)

#include <memory>
#include <string>

#include <rime/common.h>
#include <rime/component.h>
#include <rime/config.h>
#include <rime/gear/grammar.h>
#include <rime/registry.h>
#include <rime_api.h>

namespace rime {

Grammar::Component* NewCkGrammarComponent();  // ck_grammar.cc
Grammar::Component* NewSjGrammarComponent();  // sj_grammar.cc

namespace {

class DispatchGrammarComponent : public Grammar::Component {
 public:
  Grammar* Create(Config* config) override {
    string name = "ck_grammar";
    if (config) {
      config->GetString("grammar/component", &name);
    }
    if (name.empty() || name == "none") return nullptr;
    if (name == "grammar") name = "ck_grammar";
    auto* comp = Grammar::Require(name);
    if (!comp) {
      LOG(WARNING) << "librime-grammar: unknown grammar/component '" << name << "'";
      return nullptr;
    }
    return comp->Create(config);
  }
};

}  // namespace
}  // namespace rime

static void rime_word_grammar_initialize() {
  LOG(INFO) << "registering components from module 'word_grammar'.";
  rime::Registry::instance().Register("ck_grammar", rime::NewCkGrammarComponent());
  rime::Registry::instance().Register("sj_grammar", rime::NewSjGrammarComponent());
  rime::Registry::instance().Register("grammar", new rime::DispatchGrammarComponent);
}

static void rime_word_grammar_finalize() {}

RIME_REGISTER_MODULE(word_grammar)
