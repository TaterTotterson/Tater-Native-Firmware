"""Fault-inject the pinned SDK's actual patched SPI DMA setup/cleanup."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

PROJECT = Path(__file__).resolve().parents[2]
idf = Path(os.environ.get("IDF_PATH", Path.home() / ".platformio/packages/framework-espidf"))
source = idf / "components/esp_driver_spi/src/gpspi/spi_master.c"
with tempfile.TemporaryDirectory(prefix="tater-spi-dma-") as directory:
    root = Path(directory)
    driver = root / "driver"
    driver.mkdir()
    shutil.copy2(source, driver / "spi_master.c")
    command = [os.environ.get("CMAKE", "cmake"), f"-DUSB_ETH_PROJECT_DIR={root}",
               f"-DUSB_ETH_COMPONENT_DIR={driver}",
               f"-DUSB_ETH_PATCH={PROJECT / 'patches/esp-idf-5.5.4-spi-dma-cleanup.patch'}",
               f"-DUSB_ETH_PATCH_STAMP={root / 'patch.stamp'}", "-P",
               str(PROJECT / "cmake/ApplyUsbEthernetPatch.cmake")]
    for _ in range(2):
        subprocess.run(command, check=True, capture_output=True)
    patched = (driver / "spi_master.c").read_text()
    def function(name):
        start = patched.index("static SPI_MASTER_ISR_ATTR " + name)
        return patched[start:patched.index("\n}\n", start) + 3]
    harness = (PROJECT / "main/tests/test_spi_dma_cleanup_host.c").read_text()
    audio = (PROJECT / "main/boards/sat1/audio_sat1.c").read_text()
    start = audio.index("#define SAT1_SPI_MAX_TRANSFER_BYTES")
    end = audio.index(";", audio.index("DMA_ATTR static uint8_t s_spi_rx_buffer", start)) + 1
    harness = harness.replace("/* ACTUAL_SAT1_DMA_BUFFERS */", audio[start:end])
    harness = harness.replace("/* ACTUAL_UNINSTALL */", function("void uninstall_priv_desc("))
    harness = harness.replace("/* ACTUAL_SETUP */", function("esp_err_t setup_priv_desc("))
    target = root / "test.c"
    target.write_text(harness)
    executable = root / "test-spi-dma"
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer", str(target),
                    "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
