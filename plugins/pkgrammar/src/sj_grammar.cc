// sj_grammar: 善解 (BopoMola)'s word bigram (bigram.sjlm, its "通語" SJ-LM-7-9.7M, CC BY-SA 4.0) as a Rime grammar
// component: `pk_grammar/inner: sj_grammar` (the default; rescore hands its sentence search to the inner grammar, and
// async beam-search uses it for its fast pass), or `grammar/component: sj_grammar`.
//
// Rime adds a grammar's score to each word's own dictionary weight (a log frequency), so the score is how much
// likelier the word is after the word before than alone:
//   word_penalty + weight × ln(P(w | v) / P(w))   (+ the same for the sentence's end, at the input's end)
// with P(w | v) 善解's absolute discounting (its docs/spec/decoder.md §3.1), the unigram as the backoff:
//   (c(v,w) − D) / t(v) + back(v)·P(w)  when the pair was kept, else back(v)·P(w)
// v is the longest word of the model that ends the context (Rime passes the line's last two words as one string, or
// the text before it, empty at the sentence's start: v is then <s>). Words the model does not know get word_penalty
// alone (-4.0 by default, which replaces octagram's word-count prior so octagram need not be loaded). An optional
// inner grammar (`sj_grammar/inner`, "grammar" for octagram by default) is added only when `sj_grammar/inner_weight`
// is non-zero, or used as fallback when `sj_grammar/model` is absent.
//
// File format SJLM0001 (its docs/spec/models.md §3.1), little-endian: magic, V u32, N u64, eos_total u64, D f64,
// V × (u16 length + UTF-8; id 0 <s>, 1 </s>, the rest in byte order), unigram u64[V], C u32, ctx_id u32[C] (rising),
// ctx_total u64[C], ctx_off u32[C+1], E u32, next_id u32[E] (rising within each context), count u32[E].

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <rime/common.h>
#include <rime/component.h>
#include <rime/config.h>
#include <rime/deployer.h>
#include <rime/dict/mapped_file.h>
#include <rime/gear/grammar.h>
#include <rime/registry.h>
#include <rime/service.h>

namespace rime {
namespace {

class SjFile : public MappedFile {
 public:
  explicit SjFile(const path& file) : MappedFile(file) {}
  bool Open() { return OpenReadOnly(); }
  const char* data() const { return address(); }
};

template <class T>
T Read(const char* p) {
  T value;
  std::memcpy(&value, p, sizeof value);
  return value;
}

class Bigram {
 public:
  static std::shared_ptr<Bigram> Open(const path& file);

  // The id of a word, or -1.
  int Id(std::string_view word) const {
    auto it = std::lower_bound(order_.begin(), order_.end(), word,
                               [this](uint32_t id, std::string_view w) { return Word(id) < w; });
    return it != order_.end() && Word(*it) == word ? int(*it) : -1;
  }
  // The longest word of the model that ends `text` (at most kMaxChars characters), or -1.
  int LastWord(const std::string& text) const {
    size_t start = text.size();
    int best = -1;
    for (int chars = 0; chars < kMaxChars && start > 0; ++chars) {
      do --start;
      while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80);
      int id = Id(std::string_view(text).substr(start));
      if (id >= 0) best = id;
    }
    return best;
  }
  // ln(P(w | v) / P(w)), P(w) from `unigram` (or, for </s>, the end's share).
  double Pmi(int v, int w) const {
    const double pw = w == kEnd ? p_end_ : Unigram(w);
    if (pw <= 0) return 0;
    const int64_t ctx = Context(v);
    if (ctx < 0) return 0;  // no kept pairs after v: back(v) = 1, P(w | v) = P(w)
    const uint32_t from = Read<uint32_t>(ctx_off_ + 4 * ctx), to = Read<uint32_t>(ctx_off_ + 4 * (ctx + 1));
    const double total = double(Read<uint64_t>(ctx_total_ + 8 * ctx));
    uint32_t lo = from, hi = to;
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2;
      if (Read<uint32_t>(next_ + 4 * mid) < uint32_t(w)) lo = mid + 1;
      else hi = mid;
    }
    double p = back_[ctx] * pw;
    if (lo < to && Read<uint32_t>(next_ + 4 * lo) == uint32_t(w)) p += (Read<uint32_t>(count_ + 4 * lo) - D_) / total;
    return p > 0 ? std::log(p / pw) : 0;
  }
  static constexpr int kStart = 0, kEnd = 1;

 private:
  static constexpr int kMaxChars = 8;
  std::string_view Word(uint32_t id) const { return {words_ + word_off_[id], word_len_[id]}; }
  double Unigram(int w) const { return double(Read<uint64_t>(unigram_ + 8 * w)) / N_; }
  int64_t Context(int v) const {
    uint32_t lo = 0, hi = C_;
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2;
      if (Read<uint32_t>(ctx_id_ + 4 * mid) < uint32_t(v)) lo = mid + 1;
      else hi = mid;
    }
    return lo < C_ && Read<uint32_t>(ctx_id_ + 4 * lo) == uint32_t(v) ? int64_t(lo) : -1;
  }

  the<SjFile> file_;
  uint32_t V_ = 0, C_ = 0, E_ = 0;
  double N_ = 1, D_ = 0, p_end_ = 0;
  const char* words_ = nullptr;
  std::vector<uint32_t> word_off_;  // relative to words_
  std::vector<uint16_t> word_len_;
  std::vector<uint32_t> order_;  // ids by their bytes (the file's order but for <s> and </s>)
  const char *unigram_ = nullptr, *ctx_id_ = nullptr, *ctx_total_ = nullptr, *ctx_off_ = nullptr;
  const char *next_ = nullptr, *count_ = nullptr;
  std::vector<double> back_;  // per context: 1 − Σ(count − D) / total
};

std::shared_ptr<Bigram> Bigram::Open(const path& file) {
  static std::mutex lock;
  static std::map<path, std::weak_ptr<Bigram>> open;
  std::lock_guard<std::mutex> guard(lock);
  if (auto model = open[file].lock()) return model;

  auto model = std::make_shared<Bigram>();
  model->file_.reset(new SjFile(file));
  if (!model->file_->Open()) {
    LOG(ERROR) << "sj_grammar: cannot open " << file.string();
    return nullptr;
  }
  const char* const base = model->file_->data();
  const size_t size = model->file_->file_size();
  size_t o = 0;
  auto need = [&](size_t n) { return o + n <= size; };
  auto bad = [&](const char* what) {
    LOG(ERROR) << "sj_grammar: " << file.string() << ": " << what;
    return nullptr;
  };
  if (!need(8 + 4 + 8 + 8 + 8) || std::memcmp(base, "SJLM0001", 8) != 0) return bad("not an SJLM0001 file");
  o = 8;
  model->V_ = Read<uint32_t>(base + o), o += 4;
  model->N_ = double(Read<uint64_t>(base + o)), o += 8;
  const double eos_total = double(Read<uint64_t>(base + o));
  o += 8;
  model->D_ = Read<double>(base + o), o += 8;
  if (model->V_ < 2 || model->N_ <= 0) return bad("empty model");
  model->p_end_ = eos_total / model->N_;
  model->word_off_.resize(model->V_);
  model->word_len_.resize(model->V_);
  model->words_ = base;
  for (uint32_t i = 0; i < model->V_; ++i) {
    if (!need(2)) return bad("truncated vocabulary");
    const uint16_t n = Read<uint16_t>(base + o);
    o += 2;
    if (!need(n)) return bad("truncated vocabulary");
    model->word_off_[i] = uint32_t(o);
    model->word_len_[i] = n;
    o += n;
  }
  auto array = [&](size_t bytes) -> const char* {
    if (!need(bytes)) return nullptr;
    const char* p = base + o;
    o += bytes;
    return p;
  };
  if (!(model->unigram_ = array(8 * size_t(model->V_)))) return bad("truncated unigrams");
  if (!need(4)) return bad("truncated");
  model->C_ = Read<uint32_t>(base + o), o += 4;
  if (!(model->ctx_id_ = array(4 * size_t(model->C_))) || !(model->ctx_total_ = array(8 * size_t(model->C_))) ||
      !(model->ctx_off_ = array(4 * (size_t(model->C_) + 1))))
    return bad("truncated contexts");
  if (!need(4)) return bad("truncated");
  model->E_ = Read<uint32_t>(base + o), o += 4;
  if (!(model->next_ = array(4 * size_t(model->E_))) || !(model->count_ = array(4 * size_t(model->E_))))
    return bad("truncated pairs");
  if (o != size) return bad("trailing bytes");

  // Ids in byte order for Id(): the file keeps them so but for <s> and </s> (ids 0 and 1), which never match words.
  model->order_.reserve(model->V_);
  for (uint32_t i = 2; i < model->V_; ++i) model->order_.push_back(i);
  model->back_.resize(model->C_);
  for (uint32_t c = 0; c < model->C_; ++c) {
    const uint32_t from = Read<uint32_t>(model->ctx_off_ + 4 * c), to = Read<uint32_t>(model->ctx_off_ + 4 * (c + 1));
    const double total = double(Read<uint64_t>(model->ctx_total_ + 8 * c));
    if (to < from || to > model->E_ || total <= 0) return bad("bad context");
    double kept = 0;
    for (uint32_t e = from; e < to; ++e) kept += Read<uint32_t>(model->count_ + 4 * e) - model->D_;
    model->back_[c] = std::max(0.0, 1 - kept / total);
  }
  open[file] = model;
  LOG(INFO) << "sj_grammar: loaded " << file.string() << " (" << model->V_ << " words, " << model->E_ << " pairs)";
  return model;
}

// `name` in the user data directory, else in the shared one.
path FindData(const std::string& name) {
  const path given(name);
  if (given.is_absolute()) return given;
  const Deployer& deployer = Service::instance().deployer();
  for (const auto& dir : {deployer.user_data_dir, deployer.shared_data_dir}) {
    std::error_code ec;
    const path candidate = dir / given;
    if (std::filesystem::exists(candidate, ec)) return candidate;
  }
  return {};
}

class SjGrammar : public Grammar {
 public:
  SjGrammar(std::shared_ptr<Bigram> model, the<Grammar> inner, double weight, double inner_weight, double word_penalty)
      : model_(std::move(model)), inner_(std::move(inner)), weight_(weight), inner_weight_(inner_weight),
        word_penalty_(word_penalty) {}

  double Query(const string& context, const string& word, bool is_rear) override {
    double score = word_penalty_;
    if (inner_ && inner_weight_ != 0) score += inner_weight_ * inner_->Query(context, word, is_rear);
    const int w = model_->Id(word);
    if (w < 0) return score;
    const int v = context.empty() ? Bigram::kStart : model_->LastWord(context);
    if (v >= 0) score += weight_ * model_->Pmi(v, w);
    if (is_rear) score += weight_ * model_->Pmi(w, Bigram::kEnd);
    return score;
  }

 private:
  std::shared_ptr<Bigram> model_;
  the<Grammar> inner_;
  double weight_, inner_weight_, word_penalty_;
};

class SjGrammarComponent : public Grammar::Component {
 public:
  Grammar* Create(Config* config) override {
    string model_name = "sj/bigram.sjlm", inner_name = "grammar";
    double weight = 1.0, inner_weight = 0.0, word_penalty = -4.0;
    if (config) {
      config->GetString("sj_grammar/model", &model_name);
      config->GetString("sj_grammar/inner", &inner_name);
      config->GetDouble("sj_grammar/weight", &weight);
      config->GetDouble("sj_grammar/inner_weight", &inner_weight);
      config->GetDouble("sj_grammar/word_penalty", &word_penalty);
    }
    auto make_inner = [&]() -> Grammar* {
      if (inner_name.empty() || inner_name == "sj_grammar") return nullptr;
      auto* component = Grammar::Require(inner_name);
      return component ? component->Create(config) : nullptr;
    };
    const path file = FindData(model_name);
    auto model = file.empty() ? nullptr : Bigram::Open(file);
    if (!model) {
      the<Grammar> fallback(make_inner());
      if (fallback) {
        LOG(WARNING) << "sj_grammar: no model " << model_name << "; using " << inner_name << " alone";
      } else {
        LOG(ERROR) << "sj_grammar: no model " << model_name;
      }
      return fallback.release();
    }
    the<Grammar> inner(inner_weight != 0 ? make_inner() : nullptr);
    return new SjGrammar(std::move(model), std::move(inner), weight, inner_weight, word_penalty);
  }
};

}  // namespace

Grammar::Component* NewSjGrammarComponent() { return new SjGrammarComponent; }

}  // namespace rime
