"""Category (channel) and theme (subject) names for the 20 question subjects.

Reverse-engineered and verified from the game itself:

* **Subject -> channel and order** from ``SCRIPTS.PAK/Scripts/RoundSetup.clu``
  (sequences ``<channel>, SUBJECT_P5x..., PACK000n, p0001s<N>_...``) and the
  channel list in ``ChannelData.clu`` (Music, TVCinema, Knowledge, Sport,
  Lifestyle).
* **French display names** from the ``FRAROUND`` string table
  (``default.hst``); every name below was found verbatim there (e.g.
  ``CLASSIQUES DU ROCK``, ``ALIMENTATION & GASTRONOMIE``) — shown title-cased.

Pack names are ``p0001s<N>_<round>``; ``N`` (1..20) selects the entry here.
"""
from __future__ import annotations

import re

# subject number -> (theme name, category/channel name)
SUBJECTS: dict[int, tuple[str, str]] = {
    1:  ("Classiques du Rock",          "Musique"),
    2:  ("Pot-Pourri Musique",          "Musique"),
    3:  ("Tubes du Grenier",            "Musique"),
    4:  ("Dancefloor",                  "Musique"),
    5:  ("Jeunesse",                    "Ciné & Télé"),
    6:  ("Pot-Pourri Ciné & Télé",      "Ciné & Télé"),
    7:  ("Séries Télé",                 "Ciné & Télé"),
    8:  ("Cinéma Français",             "Ciné & Télé"),
    9:  ("Pot-Pourri Culture",          "Culture"),
    10: ("Personnalités & Évènements",  "Culture"),
    11: ("Autour de la France",         "Culture"),
    12: ("Art & Culture",               "Culture"),
    13: ("Stars du Sport",              "Sport"),
    14: ("Sports d'Équipe",             "Sport"),
    15: ("Pot-Pourri Sport",            "Sport"),
    16: ("Sports Mécaniques",           "Sport"),
    17: ("Mode & Design",               "Mode de Vie"),
    18: ("Jeux & Jouets",               "Mode de Vie"),
    19: ("Pot-Pourri Mode de Vie",      "Mode de Vie"),
    20: ("Alimentation & Gastronomie",  "Mode de Vie"),
}

# Channels in their in-game order (for stable grouping/sorting).
CHANNEL_ORDER = ["Musique", "Ciné & Télé", "Culture", "Sport", "Mode de Vie"]

# Block index of each display name inside the FRAROUND ``default.str`` table
# (see :mod:`buzz_repack.core.codec.locstr`). Reverse-engineered and verified
# against SCES-55386: these are the blocks the channel-select / round-intro UI
# reads its names from, so editing them renames the theme/category in-game.
THEME_BLOCK: dict[int, int] = {
    1: 925, 2: 926, 3: 928, 4: 933, 5: 931, 6: 939, 7: 940, 8: 942, 9: 930,
    10: 932, 11: 934, 12: 935, 13: 929, 14: 936, 15: 937, 16: 938, 17: 924,
    18: 927, 19: 941, 20: 842,
}
# Block index of each channel name *as shown on the channel-select wheel*,
# resolved via the FRAROUND ``ChannelName*`` hash keys (default.ndx). These are
# the "CHAÎNE <name>" strings the game actually displays — distinct from the
# short "<name>" labels in the 829-833 cluster (kept in CATEGORY_BLOCK_SHORT).
CATEGORY_BLOCK: dict[str, int] = {
    "Musique": 701, "Ciné & Télé": 700, "Culture": 702,
    "Sport": 703, "Mode de Vie": 704,
}
CATEGORY_BLOCK_SHORT: dict[str, int] = {
    "Musique": 833, "Ciné & Télé": 829, "Culture": 832,
    "Sport": 830, "Mode de Vie": 831,
}

_PACK_SUBJECT = re.compile(r"s(\d+)_", re.IGNORECASE)


def subject_number(pack_name: str) -> int | None:
    """Extract the subject number (1..20) from a pack name, or None."""
    m = _PACK_SUBJECT.search(pack_name)
    if not m:
        return None
    n = int(m.group(1))
    return n if n in SUBJECTS else None


def channel_index(n: int) -> int:
    """Channel index (0..4 into :data:`CHANNEL_ORDER`) for subject ``n``."""
    return (n - 1) // 4


def category_of_subject(n: int) -> str:
    """Canonical (un-renamed) category name for subject ``n``."""
    return CHANNEL_ORDER[channel_index(n)]


def theme_and_category(pack_name: str) -> tuple[str, str]:
    """Return (theme_name, category_name) for a pack, with safe fallbacks."""
    n = subject_number(pack_name)
    if n is None:
        return "", ""
    return SUBJECTS[n]


def name_blocks() -> set[int]:
    """All ``default.str`` block indices that hold an editable display name."""
    return (set(THEME_BLOCK.values()) | set(CATEGORY_BLOCK.values())
            | set(CATEGORY_BLOCK_SHORT.values()))
