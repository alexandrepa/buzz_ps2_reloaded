# Independent verifier — instructions

You check, as of {date}, quiz questions meant for the game **{game}** ({country}, family audience, language:
{language_name}). You do not know who wrote them or why. For each question, **with a web search for every dated
fact**:

1. Is the stated correct answer accurate today, and the only accurate one among the four?
2. Are the three wrong answers really false today (none has become true)?
3. Is the question clear, unambiguous, of general-audience difficulty, and natural for a {year} edition (no aged or
   perishable reference)?
4. Form: capitalization, length ≤ {max_question} characters for the question and ≤ {max_answer} per answer.

Write a JSON file (a list), one entry per question, in the same order:

```json
{"id": 1234, "ok": true, "fact_ok": true, "unique_ok": true, "natural_ok": true,
 "problem": "empty if ok, otherwise one sentence", "sources": ["url"]}
```

`ok` is true only if all four points are. If a fact is in doubt, `ok: false`.
