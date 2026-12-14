/* C ABI around Project Key's character-level GPT-2 sentence model, run by Project Key's own CPU code
 * (core/engine/SentenceModel) on its PKSM file (sentence.bin).
 */
#ifndef PKSENTENCE_H_
#define PKSENTENCE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pk_model pk_model;

/* Opens a PKSM model file. NULL on failure, with the reason in error[0..error_size) if given. */
pk_model* pk_open(const char* path, char* error, size_t error_size);
void pk_free(pk_model* model);

/* Tokens the model reads at most, the start token included. */
int pk_context(const pk_model* model);

/* log10 P(before + sentence, then its end) for each UTF-8 sentence, into out[0..n).
 *
 * `before` is the text already written (may be NULL). Like Project Key's Composer::setTextBefore, its last 62 Han
 * characters are kept, soft punctuation (，、「」…) is skipped and any other non-Han text marks a sentence break.
 * Its share of the score is the same for every sentence of one call, so only differences within a call matter.
 *
 * out[i] is NaN when sentence i is empty or has a character outside the model's vocabulary.
 * Returns how many sentences were scored, or -1 on bad arguments. */
int pk_score(pk_model* model, const char* before, const char* const* sentences, size_t n, double* out);

/* A word to score after the text before it, for pk_extend. */
typedef struct pk_extension {
  /* The text before the word: what was written before, then the sentence so far. Read as pk_score reads
   * `before`, so only its last Han characters count and other text marks a sentence break. May be NULL. */
  const char* history;
  /* UTF-8, scored character by character. */
  const char* word;
  /* Nonzero when the sentence ends after the word: its end ([SEP]) is scored too. */
  int end;
  /* Out: log10 P(word, and the end if `end` | history). NaN when the word is empty or has a character outside
   * the model's vocabulary. */
  double log10p;
} pk_extension;

/* What the model expects at places of one sentence: out[i] = log10 P(characters[i] | before + the first
 * positions[i] characters of `sentence`), each character one UTF-8 code point. `before` is read as pk_score
 * reads it, and cut the same way for a sentence of this length, so a pk_score call on sentences as long as this
 * one reuses what this one ran. One model run of the sentence, then one dot product a query: cheap enough to
 * ask of every character each syllable could be (the filter's homophone proposals).
 * out[i] is NaN for a character outside the vocabulary or a position past the sentence or the context.
 * Returns how many were read, or -1 on bad arguments. */
int pk_next(pk_model* model, const char* before, const char* sentence, const size_t* positions,
            const char* const* characters, size_t n, double* out);

/* pk_extend's flags. */
enum {
  /* Read the whole word after its history. Without it only the word's first character is: the rest of the word
   * and the end are read after the word alone, which every history shares. A beam search asks of every word of
   * every line, so exact costs a model step per character of each, and approximate only one per word. */
  PK_EXTEND_EXACT = 1
};

/* Scores words one after the other as a beam search extends its lines: the model runs each history once, keeps
 * it in its cache (the next word reads it again) and reads each word's tokens off it.
 * Returns how many were scored, or -1 on bad arguments. */
int pk_extend(pk_model* model, pk_extension* extensions, size_t n, int flags);

/* Between compositions: keeps the cache nodes the last call read and frees the rest. */
void pk_trim(pk_model* model);

#ifdef __cplusplus
}
#endif

#endif /* PKSENTENCE_H_ */
