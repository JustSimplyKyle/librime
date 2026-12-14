// What pksentence needs from the model: the vocabulary, and log10 P of whole token sequences.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pk {

// tools/lm-trainer/prepare.py wraps every sentence in [CLS] … [SEP].
constexpr uint32_t kStartToken = 2, kEndToken = 3;

class Scorer {
 public:
  virtual ~Scorer() = default;

  // Tokens the model reads at most, [CLS] included.
  virtual int context() const = 0;
  // The token of a code point; nullopt outside the vocabulary.
  virtual std::optional<uint32_t> token(uint32_t codepoint) const = 0;
  // log10 P(sequence, then [SEP]) after [CLS], for each token sequence, as SentenceModel::log10Probabilities:
  // a sequence longer than context() - 1 is cut there and still ends in [SEP].
  virtual std::vector<double> score(const std::vector<std::vector<uint32_t>>& sequences) = 0;
  // A word after a prefix: log10 P(word's tokens | [CLS] + prefix), and then [SEP] when `end` is set.
  struct Extension {
    const std::vector<uint32_t>* prefix;
    std::vector<uint32_t> word;
    bool end;
  };
  // log10 P of each extension, NaN past the model's context.
  // Unless `exact`, only the word's first token is read after the prefix; the rest of the word, and the end,
  // are read after [CLS] + the word alone, which every prefix shares (see pk_extend).
  virtual std::vector<double> extend(const std::vector<Extension>& extensions, bool exact) = 0;
  // log10 P(token | [CLS] + sequence's first `position` tokens) for each query (position, token): what the model
  // expects at each place of one sentence, read off one run of it. NaN past the model's context.
  virtual std::vector<double> next(const std::vector<uint32_t>& sequence,
                                   const std::vector<std::pair<size_t, uint32_t>>& queries) = 0;
  // Between compositions: drop what the next one will not read again.
  virtual void trim() {}
};

// Project Key's own CPU code (SentenceModel), on its PKSM file.
std::unique_ptr<Scorer> MakeProjectKeyScorer(const std::string& path, std::string* error);
}  // namespace pk
