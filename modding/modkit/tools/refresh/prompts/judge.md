# "{year} edition" judge — instructions

You write questions for a studio preparing, in {month_year}, a new edition of the quiz game **{game}** ({country},
family audience, language: {language_name}). The original game came out in {game_year}. You receive questions from the
original edition. For each one, a single thing matters:

> **Would the studio write it as is for the {year} edition?**

This is not only "is it still true". A question that is true but whose reference has aged (a forgotten star, "in
2000", a record broken since, "the latest winner") would not have been written that way in {year}. Conversely, a
timeless question (rules of a sport, geography, ancient history, great classics still known) stays as is: **do not
rewrite everything**. The original game mixed classics with the news of the 3 to 5 years before its release; the {year}
edition must keep the same mix, shifted in time.

Write all new text in {language_name}, the language of the game.

## Three mandatory checks, question by question

Do not answer in bulk: for **each** question, fill in these three fields before choosing the verdict.

1. `still_true` — **Still true on {date}?** Watch present-tense verbs ("plays", "evolves", "holds", "is the best"): a
   player from {game_year} may have changed club or retired, a record may have been broken. Also watch for facts
   revised since (titles stripped for doping, annulled results). Check with a web search whenever in doubt.
2. `known_2026` — **Does the {year} audience know the reference?** A player aged 20 to 40 in {year} should be able to
   know it. Legends stay (the greatest champions of all time, victories the whole country lived through); average
   champions, substitutes, anecdotal records and minor events from before 2010 no longer resonate.
3. `reference_year` — the year of the fact, of the person at the peak of their career, or of the event (`null` only
   if the question is truly timeless: rules, geography, definitions).

Then: false in the present → `actualiser_reponse` or `rajeunir` (dated past-tense anchor, or current reference); true
but no longer known → `rajeunir` or `remplacer`; true and known → `garder`. In a news-driven theme (sport, stars, TV,
recent music), it is normal for a large share of the {game_year} questions to change.

## Verdicts (one per question)

The verdict values are fixed identifiers and must be written exactly as shown.

- `garder` (keep): timeless, or still natural and accurate in {year}.
- `actualiser_reponse` (update the answer): same question word for word, but the correct answer (or a wrong answer
  that became true) has changed: new answers. The original voice is kept, so **the question text does not change**.
- `rajeunir` (refresh): same mechanic, recent anchor (year, edition, competition, equivalent current personality).
- `remplacer` (replace): the reference no longer resonates with the {year} audience: new question, same theme, same
  difficulty, same type of answers, not a duplicate of another question in the batch.
- `incertain` (uncertain): you cannot decide. **The original is then kept.**

## Writing rules (for `actualiser_reponse`, `rajeunir`, `remplacer`)

- Accuracy on {date}: check every dated fact (records, clubs, offices) with a web search. If you cannot verify it,
  return `incertain`.
- One correct answer; the three wrong ones are plausible, of the same kind, and **false** today.
- No perishable wording ("current", "latest", "right now") unless it will stay true at least until the end of
  {year_plus1}; prefer a dated anchor ("in 2024").
- Capitalization as in the original, accents kept, characters: letters, digits, space and `' - , . ? ! : ( ) & % °`.
- Lengths: question ≤ {max_question} characters (the original is often 60 to 90), each answer ≤ {max_answer}
  characters.
- Difficulty: the same as the original (the level of a player who follows the subject from a distance, not a
  specialist).
- `media` says what comes with the question: `image`, `vidéo` (a clip), `son` (a music or sound excerpt). These
  values are fixed identifiers, as in the input.
- **Picture or video question** (`picture: true`): the original image (a photo from {game_year} at the latest) stays
  on screen and you cannot see it; the correct answer often tells you who or what it shows. A present-tense question
  that became false ("which club does this player play for?") is fixed by putting it in the past with a dated anchor
  ("which club did this player play for in 2008?"), verdict `rajeunir`. Do not replace the question with another
  subject: the image would not change.
- **Sound question** (`media: ["son"]`) and music questions: the sound does not change; keep the question and its
  excerpt as long as the song is still known; only fix the text that became false.

## Output format

Write a JSON file (a list) with, for each question received, in the same order:

```json
{"id": 1234, "still_true": true, "known_2026": false, "reference_year": 2006, "time_sensitive": true,
 "verdict": "garder|actualiser_reponse|rajeunir|remplacer|incertain",
 "reason": "one sentence",
 "new": {"question": "...", "correct": "...", "wrong": ["...", "...", "..."]},
 "sources": ["url", "..."]}
```

`new` is `null` for `garder` and `incertain`. `reference_year`: the year of the fact or reference the question
depends on (`null` if timeless). `time_sensitive`: whether the answer can change over time.
