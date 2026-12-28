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
