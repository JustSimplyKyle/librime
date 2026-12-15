// ck_grammar: 千秋 (ChiaKey-Lexicon-V2)'s word bigram (bigrams.ckb, CKB2 format + unigrams.f32 extracted from
// lexicon.db, CC BY 4.0) as a Rime grammar component.
//
// File format CKB2 (ChiaKey Docs/LexiconV2Contract.md), little-endian:
//   Header (64 bytes): magic "CKB2", format u32 (1), pairing_id 16B, N u32, R u32, score_min f32, score_max f32,
//     entry_offsets_at u32 (64), strings_at u32, strings_length u32, row_offsets_at u32, rows_at u32, file_size u32.
//   entry_offsets: u32[N+1] relative to strings_at; each string is qstring\0word\0.
//   row_offsets:   u32[N+1]; rows[row_offsets[i]..row_offsets[i+1]) are u32 entries:
//                  next_id = row >> 8 (strictly increasing), q = row & 0xFF,
//                  log10_p = score_min + q * (score_max - score_min) / 255.0.
//   Entry 0 is "!" (sentence start), entry 1 is "$" (sentence end).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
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

constexpr double kLn10 = 2.302585092994046;
constexpr double kBackoff = 0.3;                 // 10^-0.522878745...
constexpr double kBosBackoff = 0.0003;           // 10^-3.522878745...
constexpr double kEosFallbackLog10 = -5.5228787; // -5.0 + log10(0.3)

class CkFile : public MappedFile {
 public:
  explicit CkFile(const path& file) : MappedFile(file) {}
  bool Open() { return OpenReadOnly(); }
  const char* data() const { return address(); }
};

template <class T>
T Read(const char* p) {
  T value;
  std::memcpy(&value, p, sizeof value);
  return value;
}

class CkBigram {
 public:
  static std::shared_ptr<CkBigram> Open(const path& file, const path& unigram_file);

  // Range [lo, hi) in order_ whose word equals `word`.
  std::pair<size_t, size_t> FindWord(std::string_view word) const {
    auto lo = std::lower_bound(order_.begin(), order_.end(), word,
                               [this](uint32_t id, std::string_view w) { return Word(id) < w; });
    auto hi = lo;
    while (hi != order_.end() && Word(*hi) == word) ++hi;
    return {size_t(lo - order_.begin()), size_t(hi - order_.begin())};
  }

  // First entry id of the longest model word ending `text` (at most kMaxChars characters), or -1.
  int LastWord(const std::string& text) const {
    size_t start = text.size();
    int best = -1;
    for (int chars = 0; chars < kMaxChars && start > 0; ++chars) {
      do --start;
      while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80);
      auto [lo, hi] = FindWord(std::string_view(text).substr(start));
      if (lo < hi) best = int(order_[lo]);
    }
    return best;
  }

  // Natural-log transition score for word range [lo, hi) in order_ after previous entry id `v` (0 for BOS).
  // When `pmi` is true, returns ln(P(w | v) / P(w)); otherwise ln(P(w | v)).
  double Transition(int v, size_t lo, size_t hi, bool pmi) const {
    const uint32_t r_from = Read<uint32_t>(row_off_ + 4 * size_t(v));
    const uint32_t r_to = Read<uint32_t>(row_off_ + 4 * (size_t(v) + 1));
    const double back = (v == kStart) ? kBosBackoff : kBackoff;
    double pw = 0.0;
    double p_cond = 0.0;
    for (size_t k = lo; k < hi; ++k) {
      const uint32_t wid = order_[k];
      const double u = std::pow(10.0, double(unigram_[wid]));
      pw += u;
      double log10_p;
      if (Lookup(r_from, r_to, wid, &log10_p)) {
        p_cond += std::pow(10.0, log10_p);
      } else {
        p_cond += back * u;
      }
    }
    if (p_cond <= 0.0 || (pmi && pw <= 0.0)) return 0.0;
    return pmi ? std::log(p_cond / pw) : std::log(p_cond);
  }

  // Natural-log EOS score ln P($ | w).
  double Eos(uint32_t wid) const {
    const uint32_t r_from = Read<uint32_t>(row_off_ + 4 * size_t(wid));
    const uint32_t r_to = Read<uint32_t>(row_off_ + 4 * (size_t(wid) + 1));
    if (r_from < r_to) {
      const uint32_t row = Read<uint32_t>(rows_ + 4 * size_t(r_from));
      if ((row >> 8) == kEnd) {
        return kLn10 * Decode(row & 0xFFu);
      }
    }
    return kLn10 * kEosFallbackLog10;
  }

  uint32_t EntryAt(size_t idx) const { return order_[idx]; }
  static constexpr int kStart = 0;
  static constexpr uint32_t kEnd = 1;

 private:
  static constexpr int kMaxChars = 8;

  double Decode(uint32_t q) const { return score_min_ + double(q) * score_step_; }

  bool Lookup(uint32_t from, uint32_t to, uint32_t target, double* out) const {
    uint32_t lo = from, hi = to;
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2;
      const uint32_t row = Read<uint32_t>(rows_ + 4 * size_t(mid));
      const uint32_t id = row >> 8;
      if (id < target) lo = mid + 1;
      else hi = mid;
    }
    if (lo < to) {
      const uint32_t row = Read<uint32_t>(rows_ + 4 * size_t(lo));
      if ((row >> 8) == target) {
        *out = Decode(row & 0xFFu);
        return true;
      }
    }
    return false;
  }

  std::string_view Word(uint32_t id) const { return {strings_ + word_off_[id], word_len_[id]}; }

  the<CkFile> file_;
  uint32_t N_ = 0, R_ = 0;
  double score_min_ = -12.0, score_step_ = 12.0 / 255.0;
  const char* strings_ = nullptr;
  const char* row_off_ = nullptr;
  const char* rows_ = nullptr;
  std::vector<uint32_t> word_off_;
  std::vector<uint16_t> word_len_;
  std::vector<uint32_t> order_;
  std::vector<float> unigram_;
};

std::shared_ptr<CkBigram> CkBigram::Open(const path& file, const path& unigram_file) {
  static std::mutex lock;
  static std::map<std::pair<path, path>, std::weak_ptr<CkBigram>> open;
  std::lock_guard<std::mutex> guard(lock);
  const auto key = std::make_pair(file, unigram_file);
  if (auto model = open[key].lock()) return model;

  auto model = std::make_shared<CkBigram>();
  model->file_.reset(new CkFile(file));
  if (!model->file_->Open()) {
    LOG(ERROR) << "ck_grammar: cannot open " << file.string();
    return nullptr;
  }
  const char* const base = model->file_->data();
  const size_t size = model->file_->file_size();
  auto bad = [&](const char* what) {
    LOG(ERROR) << "ck_grammar: " << file.string() << ": " << what;
    return nullptr;
  };
  if (size < 64 || std::memcmp(base, "CKB2", 4) != 0) return bad("not a CKB2 file");
  const uint32_t fmt = Read<uint32_t>(base + 4);
  if (fmt != 1) return bad("unsupported format");
  model->N_ = Read<uint32_t>(base + 24);
  model->R_ = Read<uint32_t>(base + 28);
  const float smin = Read<float>(base + 32);
  const float smax = Read<float>(base + 36);
  const uint32_t entry_off_at = Read<uint32_t>(base + 40);
  const uint32_t strings_at = Read<uint32_t>(base + 44);
  const uint32_t strings_len = Read<uint32_t>(base + 48);
  const uint32_t row_off_at = Read<uint32_t>(base + 52);
  const uint32_t rows_at = Read<uint32_t>(base + 56);
  const uint32_t file_size = Read<uint32_t>(base + 60);
  if (model->N_ < 2 || !(smin < smax) || file_size != size) return bad("bad header");
  if (size_t(entry_off_at) + 4 * (size_t(model->N_) + 1) > size ||
      size_t(strings_at) + size_t(strings_len) > size ||
      size_t(row_off_at) + 4 * (size_t(model->N_) + 1) > size ||
      size_t(rows_at) + 4 * size_t(model->R_) > size)
    return bad("truncated sections");

  model->score_min_ = double(smin);
  model->score_step_ = double(smax - smin) / 255.0;
  model->strings_ = base + strings_at;
  model->row_off_ = base + row_off_at;
  model->rows_ = base + rows_at;

  // Load unigram log10 probabilities (one float32 per entry).
  model->unigram_.resize(model->N_, -12.0f);
  if (!unigram_file.empty()) {
    std::ifstream in(unigram_file, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(model->unigram_.data()), std::streamsize(4 * size_t(model->N_)))) {
      return bad("cannot read unigrams.f32");
    }
  } else {
    return bad("missing unigrams.f32");
  }

  // Extract the word portion of each entry (qstring\0word\0) and sort entry ids by word.
  model->word_off_.resize(model->N_);
  model->word_len_.resize(model->N_);
  model->order_.reserve(model->N_);
  const char* const entry_off = base + entry_off_at;
  for (uint32_t i = 0; i < model->N_; ++i) {
    const uint32_t a = Read<uint32_t>(entry_off + 4 * size_t(i));
    const uint32_t b = Read<uint32_t>(entry_off + 4 * (size_t(i) + 1));
    if (b < a || b > strings_len) return bad("bad entry offset");
    const char* p = model->strings_ + a;
    const char* end = model->strings_ + b;
    const char* z1 = static_cast<const char*>(std::memchr(p, '\0', size_t(end - p)));
    if (!z1 || z1 + 1 >= end) continue;
    const char* w = z1 + 1;
    const char* z2 = static_cast<const char*>(std::memchr(w, '\0', size_t(end - w)));
    if (!z2) continue;
    const size_t wlen = size_t(z2 - w);
    if (wlen == 0 || wlen > 65535) continue;
    model->word_off_[i] = uint32_t(w - model->strings_);
    model->word_len_[i] = uint16_t(wlen);
    model->order_.push_back(i);
  }
  std::sort(model->order_.begin(), model->order_.end(),
            [&](uint32_t a, uint32_t b) { return model->Word(a) < model->Word(b); });

  open[key] = model;
  LOG(INFO) << "ck_grammar: loaded " << file.string() << " (" << model->N_ << " entries, " << model->R_ << " rows)";
  return model;
}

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

class CkGrammar : public Grammar {
 public:
  CkGrammar(std::shared_ptr<CkBigram> model, the<Grammar> inner, double weight, double inner_weight,
            double word_penalty, bool pmi)
      : model_(std::move(model)), inner_(std::move(inner)), weight_(weight), inner_weight_(inner_weight),
        word_penalty_(word_penalty), pmi_(pmi) {}

  double Query(const string& context, const string& word, bool is_rear) override {
    double score = word_penalty_;
    if (inner_ && inner_weight_ != 0) score += inner_weight_ * inner_->Query(context, word, is_rear);
    auto [lo, hi] = model_->FindWord(word);
    if (lo == hi) return score;
    const int v = context.empty() ? CkBigram::kStart : model_->LastWord(context);
    if (v >= 0) score += weight_ * model_->Transition(v, lo, hi, pmi_);
    if (is_rear) score += weight_ * model_->Eos(model_->EntryAt(lo));
    return score;
  }

 private:
  std::shared_ptr<CkBigram> model_;
  the<Grammar> inner_;
  double weight_, inner_weight_, word_penalty_;
  bool pmi_;
};

class CkGrammarComponent : public Grammar::Component {
 public:
  Grammar* Create(Config* config) override {
    string model_name = "ck/bigrams.ckb", unigram_name = "ck/unigrams.f32", inner_name = "grammar";
    double weight = 1.0, inner_weight = 0.0, word_penalty = -4.0;
    bool pmi = true;
    if (config) {
      config->GetString("ck_grammar/model", &model_name);
      config->GetString("ck_grammar/unigrams", &unigram_name);
      config->GetString("ck_grammar/inner", &inner_name);
      config->GetDouble("ck_grammar/weight", &weight);
      config->GetDouble("ck_grammar/inner_weight", &inner_weight);
      config->GetDouble("ck_grammar/word_penalty", &word_penalty);
      config->GetBool("ck_grammar/pmi", &pmi);
    }
    auto make_inner = [&]() -> Grammar* {
      if (inner_name.empty() || inner_name == "ck_grammar" || inner_name == "grammar") return nullptr;
      auto* component = Grammar::Require(inner_name);
      return component ? component->Create(config) : nullptr;
    };
    const path file = FindData(model_name);
    const path ufile = FindData(unigram_name);
    auto model = (file.empty() || ufile.empty()) ? nullptr : CkBigram::Open(file, ufile);
    if (!model) {
      the<Grammar> fallback(make_inner());
      LOG(WARNING) << "ck_grammar: no model " << model_name << (fallback ? "; using " + inner_name + " alone" : "");
      return fallback.release();
    }
    the<Grammar> inner(inner_weight != 0 ? make_inner() : nullptr);
    return new CkGrammar(std::move(model), std::move(inner), weight, inner_weight, word_penalty, pmi);
  }
};

}  // namespace

Grammar::Component* NewCkGrammarComponent() { return new CkGrammarComponent; }

}  // namespace rime
