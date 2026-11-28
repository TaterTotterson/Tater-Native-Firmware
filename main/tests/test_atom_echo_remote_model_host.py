#!/usr/bin/env python3
"""Exercise settings-generation handling while Atom's model is suspended."""
from pathlib import Path
import shutil
import subprocess
import tempfile

main = Path(__file__).resolve().parents[1]
source = (main / "wake_engine.cc").read_text()
start = source.index("bool ensure_selected_wake_model(")
function = source[start:source.index("\n}\n", start) + 3]
prelude = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define TATER_BOARD_ATOM_ECHO 1
#define ESP_LOGW(...) ((void)0)
struct tater_live_settings_t { const char *wake_word; const char *wake_word_url; uint32_t wake_settings_generation; };
struct tater_wake_model_asset_t { const char *id; };
static uint32_t s_observed_wake_settings_generation=1,s_custom_download_generation=0;
static bool s_ready=false,s_custom_download_running=false,last_force=false;
static char s_pending_wake_word[32],s_active_wake_word[32]="hey_tater",s_active_model_source[32]="url";
static bool is_custom_wake_word(const char *s) { return !std::strcmp(s,"custom_url"); }
static bool start_custom_wake_model_download(const char *,bool force) {
    last_force=force;
    if(s_custom_download_running) return s_ready;
    if(s_ready && !force) return true;
    s_ready=false; s_custom_download_running=true; ++s_custom_download_generation; return false;
}
static tater_wake_model_asset_t builtin={"hey_tater"};
static const tater_wake_model_asset_t *tater_wake_model_asset_lookup(const char *) { return &builtin; }
static bool configure_wake_model(const tater_wake_model_asset_t *) { s_ready=true; return true; }
static void set_last_errorf(const char *,const char *) {}
static void tater_protocol_send_log(const char *,const char *) {}
'''
tests = r'''
int main() {
    tater_live_settings_t settings={"custom_url","http://test/bundle.json",2};
    assert(!ensure_selected_wake_model(&settings) && last_force);
    assert(s_custom_download_generation==1 && s_observed_wake_settings_generation==2);
    // Completion must activate once, rather than repeatedly erase and reload.
    s_custom_download_running=false; s_ready=true;
    assert(ensure_selected_wake_model(&settings) && !last_force && s_custom_download_generation==1);
    settings.wake_settings_generation=3;
    assert(!ensure_selected_wake_model(&settings) && last_force);
    assert(s_custom_download_generation==2 && s_observed_wake_settings_generation==3);
    // A newer same-URL revision arriving during a request must remain pending.
    settings.wake_settings_generation=4;
    assert(!ensure_selected_wake_model(&settings));
    assert(s_observed_wake_settings_generation==3);
    s_custom_download_running=false; s_ready=true;
    assert(!ensure_selected_wake_model(&settings) && last_force);
    assert(s_custom_download_generation==3 && s_observed_wake_settings_generation==4);
    s_custom_download_running=false; s_ready=true;
    assert(ensure_selected_wake_model(&settings) && !last_force);
    puts("Atom remote model: initial activation, revision reload and in-flight settings change passed");
}
'''
with tempfile.TemporaryDirectory(prefix="tater-atom-remote-model-") as directory:
    path = Path(directory)
    (path / "test.cpp").write_text(prelude + function + tests)
    subprocess.run([shutil.which("c++") or "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", str(path / "test.cpp"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
