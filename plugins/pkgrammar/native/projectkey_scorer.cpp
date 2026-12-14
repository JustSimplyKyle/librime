// SentenceModel's own CPU code and prefix cache, on the PKSM file.
#include <algorithm>
#include <map>
#include <string>
#include <unordered_set>
#include <cmath>

#include "SentenceModel.h"
#include "scorer.h"

namespace pk {
namespace {

class ProjectKeyScorer final : public Scorer {
 public:
  bool Load(const std::string& path) { return model_.load(path); }

  int context() const override { return model_.context(); }

  std::optional<uint32_t> token(uint32_t codepoint) const override {
    std::optional<std::vector<uint32_t>> tokens = model_.encode({codepoint});
    if (!tokens) return std::nullopt;
    return (*tokens)[0];
  }

  std::vector<double> score(const std::vector<std::vector<uint32_t>>& sequences) override {
    return model_.log10Probabilities(sequences, cache_);
  }

  // Runs the nodes the extensions read, then sums log10Next over each word: one dot product a token.
  //   exact:  the prefix, then the word but its last token (which only gets predicted), unless the end follows
  //   else:   the prefix, for the word's first token, and [CLS] + the word (likewise), for the rest
  //
  // A call to log10Probabilities keeps every node it read only while the cache holds kCacheSize nodes or
  // fewer; past that it drops the ones read before its last sentence, and log10Next would run them again. So
  // the runs go in chunks, in token order, each reading at most kChunkNodes nodes.
  std::vector<double> extend(const std::vector<Extension>& extensions, bool exact) override {
    constexpr size_t kChunkNodes = ProjectKey::SentenceModel::kCacheSize * 3 / 4;
    const size_t limit = static_cast<size_t>(model_.context()) - 1;
    struct Read {
      const std::vector<uint32_t>* sequence;  // what log10Next reads tokens of
      size_t from, to;                        // its tokens [from, to) are summed; `end` adds [SEP] after `to`
      bool end;
    };
    std::vector<std::vector<uint32_t>> sequences;  // exact: prefix + word; else the words alone
    std::vector<std::vector<uint32_t>> runs;
    std::vector<std::vector<Read>> reads(extensions.size());
    // Runs are shared: the same prefix serves every word of a line, the same word every line.
    std::vector<std::vector<size_t>> runs_by_extension(extensions.size());
    std::map<std::vector<uint32_t>, size_t> runs_of;
    auto add_run = [&](size_t i, std::vector<uint32_t> run) {
      auto [at, added] = runs_of.try_emplace(std::move(run), runs.size());
      if (added) runs.push_back(at->first);
      runs_by_extension[i].push_back(at->second);
    };
    sequences.reserve(extensions.size());  // reads point into it: no reallocation
    for (size_t i = 0; i < extensions.size(); i++) {
      const Extension& e = extensions[i];
      if (e.word.empty()) continue;
      if (exact) {
        std::vector<uint32_t>& full = sequences.emplace_back(*e.prefix);
        full.insert(full.end(), e.word.begin(), e.word.end());
        add_run(i, {full.begin(), full.end() - (e.end ? 0 : 1)});
        reads[i].push_back({&full, e.prefix->size(), full.size(), e.end});
      } else {
        add_run(i, *e.prefix);
        reads[i].push_back({e.prefix, e.prefix->size(), e.prefix->size(), false});
        std::vector<uint32_t>& alone = sequences.emplace_back(e.word);
        if (alone.size() > 1 || e.end) add_run(i, {alone.begin(), alone.end() - (e.end ? 0 : 1)});
        reads[i].push_back({&alone, 1, alone.size(), e.end});
      }
    }
    for (auto& run : runs) {
      if (run.size() > limit) run.resize(limit);
    }
    std::vector<double> result(extensions.size(), std::nan(""));
    auto read_one = [&](size_t i) {
      const Extension& e = extensions[i];
      double total = 0;
      for (const Read& r : reads[i]) {
        if (r.sequence == e.prefix) {  // the first token after the prefix
          total += model_.log10Next(*e.prefix, e.prefix->size(), e.word[0], cache_);
          continue;
        }
        for (size_t j = r.from; j < r.to; j++) total += model_.log10Next(*r.sequence, j, (*r.sequence)[j], cache_);
        if (r.end) total += model_.log10Next(*r.sequence, r.to, ProjectKey::SentenceModel::kEndToken, cache_);
      }
      result[i] = total;
    };

    // Extensions in order of their first run, so those sharing a prefix fall in one chunk. A chunk takes
    // extensions while the distinct nodes its runs read stay within kChunkNodes, runs them, then reads them.
    std::vector<size_t> order;
    for (size_t i = 0; i < extensions.size(); i++) {
      if (!runs_by_extension[i].empty()) order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      return runs[runs_by_extension[a][0]] < runs[runs_by_extension[b][0]];
    });
    // The chunk a run was last added to: a run of an earlier chunk is added again, its nodes may have gone.
    std::vector<size_t> run_chunk(runs.size(), 0);
    size_t chunk_number = 1;
    std::unordered_set<std::u32string> nodes;
    std::vector<std::vector<uint32_t>> chunk;
    std::vector<size_t> members;
    auto finish = [&] {
      if (!chunk.empty()) model_.log10Probabilities(chunk, cache_);
      for (size_t i : members) read_one(i);
      chunk.clear();
      members.clear();
      nodes.clear();
      chunk_number++;
    };
    std::vector<std::u32string> fresh;
    for (size_t i : order) {
      fresh.clear();
      for (size_t r : runs_by_extension[i]) {
        std::u32string prefix;
        for (size_t d = 0; d <= runs[r].size(); d++) {
          if (d > 0) prefix += static_cast<char32_t>(runs[r][d - 1]);
          if (!nodes.count(prefix) && std::find(fresh.begin(), fresh.end(), prefix) == fresh.end()) fresh.push_back(prefix);
        }
      }
      if (!members.empty() && nodes.size() + fresh.size() > kChunkNodes) finish();
      for (auto& node : fresh) nodes.insert(std::move(node));
      for (size_t r : runs_by_extension[i]) {
        if (run_chunk[r] != chunk_number) chunk.push_back(runs[r]);
        run_chunk[r] = chunk_number;
      }
      members.push_back(i);
    }
    finish();
    return result;
  }

  // The sentence is run once (often already cached by the score call before), then each query is one dot product.
  std::vector<double> next(const std::vector<uint32_t>& sequence,
                           const std::vector<std::pair<size_t, uint32_t>>& queries) override {
    std::vector<double> result(queries.size(), std::nan(""));
    const size_t limit = static_cast<size_t>(model_.context()) - 1;
    std::vector<uint32_t> run(sequence.begin(), sequence.begin() + static_cast<ptrdiff_t>(std::min(sequence.size(), limit)));
    if (run.empty()) return result;
    model_.log10Probabilities({run}, cache_);
    for (size_t i = 0; i < queries.size(); i++) {
      // Up to `limit`: the node after the run's last token is cached too (log10Probabilities reads [END] there).
      if (queries[i].first <= limit && queries[i].first <= sequence.size())
        result[i] = model_.log10Next(sequence, queries[i].first, queries[i].second, cache_);
    }
    return result;
  }

  void trim() override { cache_.trim(); }


 private:
  ProjectKey::SentenceModel model_;
  ProjectKey::SentenceModel::Cache cache_;
};

}  // namespace

std::unique_ptr<Scorer> MakeProjectKeyScorer(const std::string& path, std::string* error) {
  auto scorer = std::make_unique<ProjectKeyScorer>();
  if (!scorer->Load(path)) {
    if (error) *error = "cannot load PKSM model " + path;
    return nullptr;
  }
  return scorer;
}

}  // namespace pk
