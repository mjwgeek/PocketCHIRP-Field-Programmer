#!/usr/bin/env python3
"""Compile the real button task with deterministic GPIO, timer, USB and action mocks.

Requires Python 3 and a host C++17 compiler (g++ by default, override with CXX).
This does not test ESP-IDF, BLE or radio behavior.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "main" / "field_programmer.cpp"
body = SOURCE.read_text()
start = body.index("void button_task(void *)")
# The task is a top-level function; find its first unindented closing brace.
end = re.search(r"^\}", body[start:], re.M)
assert end is not None
task = body[start:start + end.end()]
harness = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>
#include <utility>
#define ESP_LOGI(...) do {} while (0)
#define ESP_LOGW(...) do {} while (0)
#define ESP_LOGE(...) do {} while (0)
#define FP_STORE_GPIO 4
#define FP_WRITE_GPIO 5
#define ESP_OK 0
#define pdMS_TO_TICKS(x) (x)
using gpio_num_t = int;
using esp_err_t = int;
struct field_programmer_info_t {
    bool image_valid = true;
    bool write_recipe_valid = true;
    bool read_recipe_valid = true;
    unsigned image_size = 100;
};
struct Frame { bool usb, read_low, write_low; };
struct End {};
static std::vector<Frame> frames;
static std::vector<std::pair<char,int>> actions;
static int pos = 0;
static bool read_recipe = true;
static bool usb_bridge_connected() { return frames.at(pos).usb; }
static int gpio_get_level(gpio_num_t gpio) {
    return !(gpio == 4 ? frames.at(pos).read_low : frames.at(pos).write_low);
}
static int64_t esp_timer_get_time() { return 100000 + int64_t(pos)*25000; }
static void field_programmer_get_info(field_programmer_info_t *info) {
    *info = field_programmer_info_t{};
    info->read_recipe_valid = read_recipe;
}
static esp_err_t field_programmer_read_stored_async() {
    actions.emplace_back('R', pos); return ESP_OK;
}
static esp_err_t field_programmer_write_stored_async() {
    actions.emplace_back('W', pos); return ESP_OK;
}
static void vTaskDelay(int ticks) { assert(ticks == 25); if (++pos == int(frames.size())) throw End{}; }
"""
cases = r"""
static void add(bool usb, bool r, bool w, int steps) {
    for (int i = 0; i < steps; ++i) frames.push_back({usb,r,w});
}
static void run() {
    pos = 0; actions.clear(); try { button_task(nullptr); } catch (const End&) {}
}
static void expect(const char *label, const char *expected) {
    run();
    std::string got;
    for (auto a : actions) got += a.first;
    if (got != expected) { std::fprintf(stderr,"%s: expected %s, got %s\n",label,expected,got.c_str()); std::abort(); }
    std::printf("PASS %s\n",label);
    frames.clear();
}
int main() {
    add(true,true,false,80); expect("held READ at boot","");
    add(true,false,true,80); expect("held WRITE at boot","");
    add(true,false,false,10); add(true,false,true,30); expect("release shorter than 500 ms","");
    add(true,false,false,30); add(true,false,true,4); add(true,false,false,30); expect("press shorter than 150 ms","");
    add(true,false,false,30); add(true,true,false,80); expect("one READ while held","R");
    add(true,false,false,30); add(true,false,true,80); expect("one WRITE while held","W");
    add(true,false,false,30); add(true,false,true,10); add(true,false,false,30); add(true,false,true,10); expect("release and re-arm WRITE","WW");
    add(false,false,false,30); add(true,false,true,80); expect("USB attach with WRITE held","");
    add(true,false,false,30); add(false,true,false,40); add(true,true,false,40); expect("USB detach and reattach with READ held","");
    add(true,false,false,30); add(true,true,true,40); expect("simultaneous low lockout","");
    add(true,false,false,30); add(true,true,true,20); add(true,false,false,30); add(true,true,false,10); expect("re-arm after both-low lockout","R");
    read_recipe = false; add(true,false,false,30); add(true,true,false,20); expect("READ without recipe logs status","");
    read_recipe = true; add(false,false,false,30); add(false,true,false,20); expect("READ without USB logs status","");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path / "test.cpp").write_text(harness + "\n" + task + "\n" + cases)
    command = shlex.split(os.environ.get("CXX", "g++"))
    subprocess.run(command + ["-std=c++17", "-Wall", "-Wextra", str(path / "test.cpp"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
