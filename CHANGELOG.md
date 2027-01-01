# Changelog

What changes for a user of lci. The notes of each release list its pull requests.

## Unreleased

### Changed

- `lci search`, `dict`, `name-check`, `symbols`, `inspect` and `browse` leave out the word `function` where the signature
  says it: `a.go:6: func signin(...)`, not `a.go:6: function func signin(...)`. `--json` is unchanged.
- `lci search` that finds nothing names on stderr the option that may help: `-E` for a pattern that looks like a regex,
  `-i` where case was heeded.

### Removed

- `include=safety` and `include=deps` of the MCP tool `search`, which added nothing. Each is now an error that names the
  add-ons there are.
- Options that did nothing. Each now fails with exit code 1 and
  `The following argument was not expected: <option>`:
  - the global `-d`/`--daemon`; `lci server --daemon` still starts the background server
  - `lci search --light`, `--compare-search`, `--template-strings` and `--ids`; object IDs are in the answer unless
    `--no-ids` is given
  - `lci debug info`, `validate` and `export --incremental`/`--inc`
- `lci search --rank-by proximity` and `similarity`, which ranked by relevance. The values are `relevance`, `recency`
  and `file-type`.
- `search_count` and `avg_search_time_ms` in `lci status --json` and `lci debug export`: they were always 0.
