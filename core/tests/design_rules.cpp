// The core is plain C++: no ESPHome, no Arduino, no ESP-IDF, no sleeping.
#include <doctest/doctest.h>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

bool is_word_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// True when `word` appears in `text` and is not the end of a longer word.
bool has_word_start(const std::string &text, const std::string &word) {
  for (size_t pos = text.find(word); pos != std::string::npos; pos = text.find(word, pos + 1)) {
    if (pos == 0 || !is_word_char(text[pos - 1])) return true;
  }
  return false;
}

}  // namespace

TEST_CASE("core_sources_have_no_esphome") {
  size_t files = 0;
  for (const fs::directory_entry &entry : fs::directory_iterator(UPLINK_COMPONENT_DIR)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("uplink_", 0) != 0) continue;
    files++;
    std::ifstream in(entry.path(), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    CAPTURE(name);
    CHECK(text.find("#include \"esphome/") == std::string::npos);
    CHECK(text.find("#include <esphome/") == std::string::npos);
    // ArduinoJson is the one allowed library with that name.
    std::string no_json = text;
    for (size_t at; (at = no_json.find("<ArduinoJson.h>")) != std::string::npos;) no_json.erase(at, 15);
    CHECK(no_json.find("#include <Arduino") == std::string::npos);
    CHECK(text.find("#include \"Arduino") == std::string::npos);
    CHECK(!has_word_start(text, "esp_"));
    CHECK(text.find("vTaskDelay") == std::string::npos);
    CHECK(text.find("std::chrono") == std::string::npos);
    CHECK(text.find("sleep_for") == std::string::npos);
    CHECK(text.find("usleep") == std::string::npos);
  }
  CHECK(files >= 5);
}
