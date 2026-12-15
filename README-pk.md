# librime with `librime-grammar` (`ck_grammar` / `sj_grammar`)

This fork (branch `pk`) builds Weasel's `rime.dll` from **unpatched upstream librime 1.18.0** with
[rime-pk-rerank](https://tangled.org/simplykyle.tngl.sh/rime-gpt2-grammar)'s word-bigram grammar plugin
(`ck_grammar` for ChiaKey-Lexicon-V2, `sj_grammar` for BopoMola).

- **No source patches to `src/`:** `plugins/grammar/` registers directly as librime's standard `"grammar"` component.
- `plugins/grammar/`: synced from `rime-plugin/` in `rime-gpt2-grammar`.
- `.github/workflows/pk-release.yml`: MSVC x64 with `librime-lua`, `librime-predict`, and `librime-grammar`, as
  Weasel's own `rime.dll` is built. Every push to `pk` replaces the pre-release `latest` (its tag moved to that
  commit); a tag `*-pk*` publishes a release that stays.

`rime-pk-rerank`'s Windows installer puts that `rime.dll` in place of Weasel's when you enable ChiaKey's word bigram.
