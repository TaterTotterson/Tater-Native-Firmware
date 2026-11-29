"""Check real sound selection for full and reduced firmware catalogs."""
import os
from pathlib import Path
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
source = (MAIN / "wake_sound_assets.c").read_text()
start = source.index("const tater_wake_sound_asset_t *tater_wake_sound_asset_lookup(")
function = source[start:source.index("\n}\n", start) + 3]
harness = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef struct { const char *id; const uint8_t *data, *end; } tater_wake_sound_asset_t;
static const tater_wake_sound_asset_t s_assets[] = {
    {"wake_word_triggered", 0, 0}, {"waterdrop", 0, 0}
};
/* REAL_LOOKUP */
int main(void) {
    /* Remote selectors must reach the URL loader even in a reduced catalog. */
    const char *remote[] = {0, "", "no_sound", "custom", "custom_url"};
    for (unsigned i = 0; i < sizeof(remote)/sizeof(remote[0]); ++i)
        assert(tater_wake_sound_asset_lookup(remote[i]) == 0);
    assert(strcmp(tater_wake_sound_asset_lookup("default")->id, "wake_word_triggered") == 0);
    assert(strcmp(tater_wake_sound_asset_lookup("waterdrop")->id, "waterdrop") == 0);
#if TATER_BOARD_RESPEAKER_XVF3800 || TATER_BOARD_ATOM_ECHO
    assert(strcmp(tater_wake_sound_asset_lookup("omitted_catalog_sound")->id, "wake_word_triggered") == 0);
#else
    assert(tater_wake_sound_asset_lookup("omitted_catalog_sound") == 0);
#endif
    return 0;
}
'''.replace("/* REAL_LOOKUP */", function)
with tempfile.TemporaryDirectory(prefix="tater-wake-sound-assets-") as directory:
    root = Path(directory)
    target = root / "test.c"
    target.write_text(harness)
    for name, respeaker, atom in (("full", 0, 0), ("respeaker", 1, 0), ("atom", 0, 1)):
        executable = root / name
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", f"-DTATER_BOARD_RESPEAKER_XVF3800={respeaker}",
                        f"-DTATER_BOARD_ATOM_ECHO={atom}", str(target), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
        print(f"PASS {name}: remote sound bypasses catalog fallback; built-in selection preserved")
