#include "pksentence.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "scorer.h"

namespace {

// Composer.cpp: kSentenceBeforeLength and kSentenceBeforeStep.
constexpr size_t kBeforeLength = 62;
constexpr size_t kBeforeStep = 16;
constexpr uint32_t kBreak = 0;  // a sentence ends here and the next one starts

// Decodes UTF-8; malformed bytes become U+FFFD, which no vocabulary has.
std::vector<uint32_t> CodePoints(std::string_view text) {
  std::vector<uint32_t> points;
  points.reserve(text.size() / 3 + 1);
  for (size_t i = 0; i < text.size();) {
    const auto b = static_cast<unsigned char>(text[i]);
    int extra = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : -1;
    if (extra < 0 || static_cast<size_t>(extra) >= text.size() - i) {  // a lead byte without its continuation
      points.push_back(0xFFFD);
      i++;
      continue;
    }
    uint32_t c = extra == 0 ? b : b & (0x3F >> extra);
    bool ok = true;
    for (int k = 1; k <= extra; k++) {
      const auto t = static_cast<unsigned char>(text[i + static_cast<size_t>(k)]);
      if ((t & 0xC0) != 0x80) {
        ok = false;
        break;
      }
      c = (c << 6) | (t & 0x3F);
    }
    if (!ok) {
      points.push_back(0xFFFD);
      i++;
      continue;
    }
    points.push_back(c);
    i += static_cast<size_t>(extra) + 1;
  }
  return points;
}

bool IsHan(uint32_t c) {
  return (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) ||
         (c >= 0x20000 && c <= 0x3134F);
}

bool IsSoft(uint32_t c) {
  static constexpr std::u32string_view kSoft = U"，、：「」『』（）〈〉《》“”‘’—…·－ 　";
  return kSoft.find(static_cast<char32_t>(c)) != std::u32string_view::npos;
}

}  // namespace

struct pk_model {
  std::unique_ptr<pk::Scorer> scorer;
  std::mutex lock;

  // The text before as tokens, sentence breaks as [SEP][CLS] (Composer::walk).
  std::vector<uint32_t> Before(const char* text) const {
    if (!text || !*text) return {};
    std::vector<uint32_t> points = CodePoints(text);
    std::vector<uint32_t> kept;  // backwards
    size_t han = 0;
    for (size_t i = points.size(); i > 0 && han < kBeforeLength; i--) {
      const uint32_t c = points[i - 1];
      if (IsHan(c)) {
        kept.push_back(c);
        han++;
      } else if (!IsSoft(c) && (kept.empty() || kept.back() != kBreak)) {
        kept.push_back(kBreak);
      }
    }
    if (han == 0) return {};
    std::vector<uint32_t> tokens;  // still backwards
    for (uint32_t c : kept) {
      if (c == kBreak) {
        tokens.push_back(pk::kStartToken);
        tokens.push_back(pk::kEndToken);
        continue;
      }
      std::optional<uint32_t> token = scorer->token(c);
      if (!token) break;
      tokens.push_back(*token);
    }
    std::reverse(tokens.begin(), tokens.end());
    // A break with nothing before it says nothing.
    while (tokens.size() >= 2 && tokens[0] == pk::kEndToken) tokens.erase(tokens.begin(), tokens.begin() + 2);
    return tokens;
  }

  // As much of the text before as fits beside a sentence of `longest` tokens, cut at a multiple of kBeforeStep
  // so the cached prefix stays the same while the composition grows (pk_score, pk_next).
  std::vector<uint32_t> Prefix(const char* text, size_t longest) const {
    std::vector<uint32_t> prefix = Before(text);
    if (prefix.empty()) return prefix;
    const size_t room = static_cast<size_t>(std::max(0, scorer->context() - 1 - static_cast<int>(longest)));
    size_t start = prefix.size() > room ? prefix.size() - room : 0;
    start = std::min(prefix.size(), (start + kBeforeStep - 1) / kBeforeStep * kBeforeStep);
    if (start >= prefix.size()) return {};
    prefix.erase(prefix.begin(), prefix.begin() + static_cast<ptrdiff_t>(start));
    return prefix;
  }

  std::optional<std::vector<uint32_t>> Encode(const char* text) const {
    std::vector<uint32_t> tokens;
    for (uint32_t c : CodePoints(text)) {
      std::optional<uint32_t> token = scorer->token(c);
      if (!token) return std::nullopt;
      tokens.push_back(*token);
    }
    return tokens;
  }
};

namespace {

void SetError(char* error, size_t size, const std::string& message) {
  if (error && size) std::snprintf(error, size, "%s", message.c_str());
}

}  // namespace

extern "C" {

pk_model* pk_open(const char* path, char* error, size_t error_size) {
  if (!path) {
    SetError(error, error_size, "no model path");
    return nullptr;
  }
  std::string why;
  std::unique_ptr<pk::Scorer> scorer = pk::MakeProjectKeyScorer(path, &why);
  if (!scorer) {
    SetError(error, error_size, why);
    return nullptr;
  }
  auto* m = new (std::nothrow) pk_model;
  if (!m) return nullptr;
  m->scorer = std::move(scorer);
  return m;
}

void pk_free(pk_model* model) { delete model; }

int pk_context(const pk_model* model) { return model ? model->scorer->context() : 0; }

int pk_score(pk_model* model, const char* before, const char* const* sentences, size_t n, double* out) {
  if (!model || (n > 0 && (!sentences || !out))) return -1;
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  std::lock_guard<std::mutex> guard(model->lock);

  std::vector<std::vector<uint32_t>> encoded;
  std::vector<size_t> index;
  size_t longest = 0;
  for (size_t i = 0; i < n; i++) {
    out[i] = kNaN;
    if (!sentences[i] || !*sentences[i]) continue;
    std::optional<std::vector<uint32_t>> tokens = model->Encode(sentences[i]);
    if (!tokens || tokens->empty()) continue;
    longest = std::max(longest, tokens->size());
    encoded.push_back(std::move(*tokens));
    index.push_back(i);
  }
  if (encoded.empty()) return 0;

  const std::vector<uint32_t> prefix = model->Prefix(before, longest);
  for (std::vector<uint32_t>& tokens : encoded) tokens.insert(tokens.begin(), prefix.begin(), prefix.end());

  std::vector<double> lm = model->scorer->score(encoded);
  for (size_t j = 0; j < index.size(); j++) out[index[j]] = lm[j];
  return static_cast<int>(index.size());
}

int pk_extend(pk_model* model, pk_extension* extensions, size_t n, int flags) {
  if (!model || (n > 0 && !extensions)) return -1;
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  std::lock_guard<std::mutex> guard(model->lock);

  // Lines of one beam position share their history across many words: read each once.
  std::unordered_map<std::string_view, size_t> seen;
  std::vector<std::vector<uint32_t>> histories;
  std::vector<pk::Scorer::Extension> work;
  std::vector<size_t> index, source;  // per work item: its history, its extension
  work.reserve(n);
  index.reserve(n);
  source.reserve(n);
  const size_t context = static_cast<size_t>(model->scorer->context());
  for (size_t i = 0; i < n; i++) {
    pk_extension& e = extensions[i];
    e.log10p = kNaN;
    if (!e.word || !*e.word) continue;
    std::optional<std::vector<uint32_t>> word = model->Encode(e.word);
    if (!word || word->size() + 1 >= context) continue;
    auto [at, added] = seen.try_emplace(e.history ? e.history : "", histories.size());
    if (added) histories.push_back(model->Before(e.history));
    work.push_back({nullptr, std::move(*word), e.end != 0});
    index.push_back(at->second);
    source.push_back(i);
  }
  if (work.empty()) return 0;

  // As in pk_score, the history is cut to fit beside the word at a multiple of kBeforeStep, so the cached
  // prefix stays the same while the sentence grows. Each history gets one cut, for its longest word.
  std::vector<size_t> longest(histories.size(), 0);
  for (size_t j = 0; j < work.size(); j++) {
    longest[index[j]] = std::max(longest[index[j]], work[j].word.size() + (work[j].end ? 1 : 0));
  }
  for (size_t h = 0; h < histories.size(); h++) {
    std::vector<uint32_t>& prefix = histories[h];
    const size_t room = context - 1 > longest[h] ? context - 1 - longest[h] : 0;
    if (prefix.size() <= room) continue;
    size_t start = prefix.size() - room;
    start = std::min(prefix.size(), (start + kBeforeStep - 1) / kBeforeStep * kBeforeStep);
    prefix.erase(prefix.begin(), prefix.begin() + static_cast<ptrdiff_t>(start));
    // A break left first says nothing.
    while (prefix.size() >= 2 && prefix[0] == pk::kEndToken) prefix.erase(prefix.begin(), prefix.begin() + 2);
  }
  for (size_t j = 0; j < work.size(); j++) work[j].prefix = &histories[index[j]];

  std::vector<double> lm = model->scorer->extend(work, (flags & PK_EXTEND_EXACT) != 0);
  if (lm.size() != work.size()) return -1;
  for (size_t j = 0; j < work.size(); j++) extensions[source[j]].log10p = lm[j];
  return static_cast<int>(work.size());
}

int pk_next(pk_model* model, const char* before, const char* sentence, const size_t* positions,
            const char* const* characters, size_t n, double* out) {
  if (!model || !sentence || (n > 0 && (!positions || !characters || !out))) return -1;
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  for (size_t i = 0; i < n; i++) out[i] = kNaN;
  std::lock_guard<std::mutex> guard(model->lock);
  std::optional<std::vector<uint32_t>> tokens = model->Encode(sentence);
  if (!tokens || tokens->empty()) return 0;
  const size_t length = tokens->size();
  const std::vector<uint32_t> prefix = model->Prefix(before, length);
  tokens->insert(tokens->begin(), prefix.begin(), prefix.end());
  std::vector<std::pair<size_t, uint32_t>> queries;
  std::vector<size_t> index;
  for (size_t i = 0; i < n; i++) {
    if (!characters[i] || positions[i] > length) continue;
    std::vector<uint32_t> points = CodePoints(characters[i]);
    if (points.size() != 1) continue;
    std::optional<uint32_t> token = model->scorer->token(points[0]);
    if (!token) continue;
    queries.emplace_back(prefix.size() + positions[i], *token);
    index.push_back(i);
  }
  if (queries.empty()) return 0;
  std::vector<double> lm = model->scorer->next(*tokens, queries);
  if (lm.size() != queries.size()) return -1;
  for (size_t j = 0; j < index.size(); j++) out[index[j]] = lm[j];
  return static_cast<int>(index.size());
}

void pk_trim(pk_model* model) {
  if (!model) return;
  std::lock_guard<std::mutex> guard(model->lock);
  model->scorer->trim();
}

}  // extern "C"
