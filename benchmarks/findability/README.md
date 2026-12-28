# Findability

Does a search by plain words name the right function or type?

`questions.json` has 48 questions over three repositories at a fixed commit
(one of them not ours), 16 each, in four kinds of 12: words of the name, of the
parent, of the comment, and words that the code does not use. Half of them
(`dev`) may be looked at while the ranking is changed. The other half (`test`)
is only counted. They were written before the ranking was changed.

```sh
python3 benchmarks/findability/measure.py --lci build/release/src/lci --out after.json
python3 benchmarks/findability/measure.py --lci build/release/src/lci --out control.json --control
```

The script fetches the repositories, asks each question of `lci search` and of
the MCP tool `search`, and counts the places shown up to the right one.

`before.json` is lci at b0ed8cd2, before the work on findability:

| | first 3 | first 10 |
|---|---|---|
| `lci search` | 0 of 48 | 0 of 48 |
| MCP `search` | 4 of 48 | 7 of 48 |

The command line looked for the words as one piece of text, which no line had.
The control asks for the name of each answer instead, to show that the script
can see a right answer: 44 and 47 of 48 on the command line, 38 and 45 over MCP.

`after.json` is lci with the dictionary, the same on both ways in:

| | first 3 | first 10 |
|---|---|---|
| all | 31 of 48 | 36 of 48 |
| `dev` | 15 of 24 | 18 of 24 |
| `test` | 16 of 24 | 18 of 24 |
| words of the name | 12 of 12 | 12 of 12 |
| words of the comment | 9 of 12 | 11 of 12 |
| words of the parent | 6 of 12 | 9 of 12 |
| words the code does not use | 4 of 12 | 4 of 12 |

Two of the questions came with the task. "worktree folder" finds
`GitBacklogWorktrees.FolderFor` first. "checkout directory" does not find it
in the first ten: its name and comment do not say "directory", many others do,
and the repository has no glossary at that commit. With `CONTEXT.md` saying that a worktree
folder is not to be called a checkout directory, it comes first. A weight for
lci's own synonyms that brings it to the third place without a glossary puts
them above the words of the project, so it was not taken.

## Characters

`characters.py` counts what is read to learn about the first answer of each
question. The medians in `characters.json`:

| | characters |
|---|---|
| the whole file | 10674 |
| the lines of the element with `sed` | 839 |
| `lci show` | 926 |
| `--levels tags,name,signature` | 271 |
| `--levels signature` | 240 |
| `--levels summary` | 217 |
| `--levels signature,summary,parent` | 498 |
| `--levels all` | 909 |

## Names

`names.py` asks `lci git-analyze --focus words` about ten commits of each
repository. `names.json` has the answers, with `agree` set by one reader, the
agent that wrote the check: 12 findings on 1177 changed elements, 2 of them
right. Most of the others are a name and its plural. The check needs 8 of 10 to
be on by default, so it is off.

## Cost

`cost.py` lets two builds take turns, seven times each. The medians in
`cost.json`, against main at aa937a24:

| | indexing | memory | first question | again |
|---|---|---|---|---|
| beagle-term, before | 15.2 s | 742 MB | 19 ms | 19 ms |
| beagle-term, after | 16.3 s | 804 MB | 792 ms | 28 ms |
| flask, before | 0.2 s | 41 MB | 7 ms | 6 ms |
| flask, after | 0.2 s | 42 MB | 16 ms | 7 ms |
| agnt, before | 7.9 s | 490 MB | 15 ms | 14 ms |
| agnt, after | 8.7 s | 518 MB | 346 ms | 22 ms |

Indexing varies much from run to run (7.4 to 11.0 s before and 7.7 to 12.3 s
after on agnt), and in an earlier round of seven it came out 7 % shorter on
beagle-term and 3 % longer on agnt: no difference is shown either way.

The first question in plain words builds the dictionary, once for each state of
the index.
