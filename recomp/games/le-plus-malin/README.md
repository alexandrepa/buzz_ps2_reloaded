# Buzz! Le Plus Malin des… (2009)

General-knowledge quiz with a channel wheel and themes, 1 to 4 players (8 with this port's mod). Each country has its own
version with its own questions; the FR, ES/PT and Nordic discs (February-March 2009) share the same code (identical ELFs,
or differing by 30 bytes of internal names).

| Version | Disc (ELF) | Profile | Status |
|---|---|---|---|
| Le Plus Malin des Français (FR) | SCES-55386 (`SCES_553.86`) | none: **reference** game, its addresses are the runtime defaults (`game_profile.h`) | complete game, 60 Hz, 4K, 8 players and 7 rounds for 8, phone buzzers |
| ¿Qué Sabes de tu País? (ES) / Quem é o Génio Português? (PT) | SCES-55388 (`SCES_553.88`) | [`SCES_553.88.profile`](SCES_553.88.profile) (same as the defaults) | **ELF byte-identical to the French one**: the French binary runs it unchanged; the game asks for the country at start (España / Portugal); menus and a 4-player game in Spanish (4 min, no freeze), Portuguese menu |
| Brain of the World (international EN / DK / NO) | SCES-55423 (`SCES_554.23`) | [`SCES_554.23.profile`](SCES_554.23.profile) (same as the defaults) | **same code as the French one** (30 bytes of internal names differ, no address): the French binary runs it; language chosen at start (International / Dansk / Norsk); 4-player game in English (7 min, no freeze), 7-round mod for 8 players (6 players in the bomb round) |

Other countries probably have their own version: contributions are welcome (`tools/port/profile.py ELF --family le-plus-malin`).
