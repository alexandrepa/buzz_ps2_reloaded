# Disc and archives

## `.PAK` = stored ZIP

A `.PAK` is a plain ZIP archive whose entries are **stored** (method 0). The game's reader
(`Pak_ParseCentralDirectory`, 0x240918) walks the central directory up to the EOCD record and **fails on any compressed
entry** — re-zipping with deflate gives a disc that does not boot or misses files.

- Entry names are lower-cased, hashed (`HashString64`, 0x127E68) and kept in a `std::map`: **the order of entries does
  not matter**, files appended at the end of an archive are found.
- The central directory is read whole (its size comes from the file), there is no fixed buffer.
- `FRASPEAK.PAK` and `SONGCLIP.PAK` align the *data* of each entry on 2048 bytes (zero padding before each local header);
  `tools/buzz_iso_tool.py` keeps that per-entry padding when it rebuilds an archive, and new entries copy the metadata of
  an existing one (`build_content.Paks.put(..., like=...)`).

## Rebuilding an ISO without re-mastering

The ISO is never re-mastered (no `mkisofs`): `build_content.Paks.write` copies the original image and patches it.

1. A modified PAK that still fits in its original extent is written in place (the rest of the extent is zeroed).
2. A bigger one is appended at the end of the image, sector-aligned.
3. Its ISO 9660 directory record is patched: extent LBA (both-endian) and size (both-endian).

An un-modified extract → build cycle gives back the identical disc. The game reads files through the directory
records, so moved PAKs are found; the resulting ISO grows past the DVD-5 size, which PCSX2 does not mind.

## Audit

`tools/analysis/buzz_iso_audit.py ORIGINAL.iso MODDED.iso` re-does the checks the engine does (or should do):
stored PAK entries, HST block count vs HDR `nblocks`, a voice file for every question, text length/charset vs the
original, RSV frame alignment and terminators. `build_content.py` runs it after every build.
