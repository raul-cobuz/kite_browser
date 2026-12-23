"""Validate gettext catalogs and flag regressions against the tracked template."""
import gettext
import io
from pathlib import Path
import subprocess


def catalog(path):
    data = subprocess.check_output(["msgfmt", "--check", "-o", "-", str(path)])
    return gettext.GNUTranslations(io.BytesIO(data))


template = Path("po/kite.pot")
# Compile an English identity catalog so multiline entries count only once.
identity = subprocess.check_output(["msgen", str(template)])
compiled = subprocess.check_output(["msgfmt", "-o", "-", "-"], input=identity)
keys = set(gettext.GNUTranslations(io.BytesIO(compiled))._catalog) - {""}
minimum = {"fr": 358, "de": 358, "es": 358, "ro": 90, "it": 90}
failed = False
for language, floor in minimum.items():
    translated = keys.intersection(catalog(Path("po") / (language + ".po"))._catalog)
    print(f"{language}: {len(translated)}/{len(keys)} ({len(translated)/len(keys):.1%})")
    if len(translated) < floor:
        failed = True
if failed:
    raise SystemExit("Translation coverage decreased")
