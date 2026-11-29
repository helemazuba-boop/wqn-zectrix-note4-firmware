#!/usr/bin/env python3
"""Exercise the developer Gray16 command paths with SPI and owner-task ports."""

from pathlib import Path
import subprocess
import tempfile

from test_epd_refresh_windows import function


def main():
    root = Path(__file__).resolve().parents[1]
    component = root / "components/display_service"
    driver = (component / "display_service.cpp").read_text()
    owner = (root / "main/ui/ui_refresh.cpp").read_text()
    fixture = (root / "scripts/testdata/epd_gray16_test.cpp").read_text()
    owner_start = owner.index("struct Gray16TestRequest {")
    sections = {
        "@@TRACE_TYPE@@": function(driver, "struct Gray16TestTrace {") + ";",
        "@@TRACE_TX@@": function(driver, "esp_err_t TransmitDisplayWrite("),
        "@@WINDOW@@": function(driver, "esp_err_t SetPartialWindow("),
        "@@TRIGGER@@": function(driver, "static esp_err_t TriggerGrayBatch("),
        "@@MONO_TRIGGER@@": function(driver, "esp_err_t TriggerDisplayUpdate("),
        "@@TEST_DRIVER@@": driver[driver.index("constexpr auto kGray16TestSingleLut"):
                                  driver.index("esp_err_t RunGray16TestDither(")],
        "@@DITHER@@": function(driver, "esp_err_t RunGray16TestDither("),
        "@@RUNNER@@": function(driver, "esp_err_t RunGray16Test("),
        "@@OWNER@@": (
            owner[owner_start:owner.index("#endif  // CONFIG_WQN_GRAY16_TEST_ENABLE", owner_start)]
            + function(owner, "void RequestGray16Test(")
            + function(owner, "void CancelGray16Test(")
        ),
    }
    for marker, production in sections.items():
        assert fixture.count(marker) == 1, marker
        fixture = fixture.replace(marker, production)

    with tempfile.TemporaryDirectory(prefix="note4-gray16-test-") as directory:
        binary = Path(directory) / "gray16-test"
        (Path(directory) / "esp_err.h").write_text("#pragma once\nusing esp_err_t = int;\n")
        subprocess.run(
            ["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", directory,
             "-I", str(component / "include"), "-I", str(component / "private_include"),
             "-x", "c++", "-", "-o", str(binary)],
            input=fixture, text=True, check=True, timeout=45,
        )
        subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == "__main__":
    main()
