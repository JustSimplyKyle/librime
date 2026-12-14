#ifndef RIME_GRAMMAR_H_
#define RIME_GRAMMAR_H_

#include <rime/common.h>
#include <rime/component.h>

namespace rime {

class Config;

class Grammar : public Class<Grammar, Config*> {
 public:
  virtual ~Grammar() {}
  virtual double Query(const string& context,
                       const string& word,
                       bool is_rear) = 0;

  // One word to score, and the line it would extend.
  struct Request {
    // What Query reads: the line's last two words, or the preceding text
    // when the line is empty.
    const string* context;
    // The text before the composition (from the commit history, or the
    // segments before), and the line's words so far, all of them.
    const string* preceding_text;
    const string* line_text;
    const string* word;
    bool is_rear;
    // Out: what Query would return.
    double score;
  };

  // Scores every request of a batch: the sentence maker gathers all the
  // words it extends lines with from one position. A grammar that reads the
  // whole line (preceding_text + line_text), or that runs faster on many
  // words at once, overrides it. By default it is Query on each.
  virtual void QueryBatch(vector<Request>& requests) {
    for (auto& request : requests) {
      request.score =
          Query(*request.context, *request.word, request.is_rear);
    }
  }

  // log(1e-6) ≈ -13.81: the score of every word without a grammar.
  static constexpr double kPenalty = -13.815510557964274;

  inline static double Evaluate(const string& context,
                                const string& entry_text,
                                double entry_weight,
                                bool is_rear,
                                Grammar* grammar) {
    return entry_weight +
           (grammar ? grammar->Query(context, entry_text, is_rear) : kPenalty);
  }
};

}  // namespace rime

#endif  // RIME_GRAMMAR_H_
