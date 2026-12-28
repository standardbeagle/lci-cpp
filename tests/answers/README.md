# Are lci's answers right?

These scripts ask lci the questions that a language server has already answered, on six
public repositories at fixed commits, and count the right answers.
The last results are in [docs/ANSWERS.md](../../docs/ANSWERS.md).

    tests/answers/run.sh build/release/src/lci ~/.cache/lci-answers

The first run fetches the repositories and language servers and runs the build tools of
those repositories (about 1 GB). Later runs reuse the stored answers.

- `setup.sh` fetches; `truth.sh` and `oracle.py` store what the language servers say.
- `compare.py` asks lci about a random sample, the same on every run: 14 files and 30
  symbols a language.
- `outlines.py` compares the functions and types of every file with `lci browse`.
- `effects.py` writes down the side effects of every function; `--diff` compares two
  versions of lci. It needs no language server.

An answer is **complete**, or **short and says so** in its own text, or **wrong**:
something in it is false, or something is left out without a word.

It is no part of ctest: it needs the network, five language servers and some minutes.
