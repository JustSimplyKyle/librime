# librime with pk_grammar

This fork (branch `pk`) builds Weasel's `rime.dll` with
[rime-pk-rerank](https://tangled.org/simplykyle.tngl.sh/rime-gpt2-grammar)'s `beam-search` mode: Project Key's
sentence model inside Rime's own sentence search, as its grammar.

- `src/rime/gear/grammar.h`, `poet.cc`: rime-pk-rerank's `patches/librime-grammar-batch.patch`, ported to 1.18.0
  (the beam asks its grammar for all of a position's words at once).
- `plugins/pkgrammar/`: the `pk_grammar` plugin, synced from rime-pk-rerank with its `tools/sync-librime-fork.sh`;
  `fetch-sources.ps1` clones the Project Key and McBopomofo revisions in `sources.txt`.
- `.github/workflows/pk-release.yml`: MSVC x64 with librime-lua, librime-octagram, librime-predict and pk_grammar,
  as Weasel's own `rime.dll` is built. Every push to `pk` replaces the pre-release `latest` (its tag moved to that
  commit); a tag `*-pk*` (e.g. `1.18.0-pk.1`) publishes a release that stays.

rime-pk-rerank's Windows installer puts that `rime.dll` in place of Weasel's when you choose beam-search.
