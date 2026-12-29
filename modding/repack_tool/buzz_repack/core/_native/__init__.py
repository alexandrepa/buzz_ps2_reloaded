"""Vendored, validated low-level engine for Buzz! PS2 formats.

These modules were reverse-engineered and verified byte-perfect against the
original game (SHA-256 identical ISO round-trip, 180/180 round packs). They are
imported here *unmodified* so their proven behaviour is preserved exactly.

They cross-import each other by bare module name (e.g. ``import
buzz_round_codec``), so :mod:`buzz_repack.core.native` puts this directory on
``sys.path`` before importing them.

Do not edit files in this directory by hand. If a codec needs a fix, fix it in
the upstream research repo and re-vendor.
"""
