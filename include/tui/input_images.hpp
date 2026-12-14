#pragma once
#include <cstddef>
#include <string>

namespace tui {
void setup_image_input();
int image_span(const char* text, size_t length, size_t position, size_t* start, size_t* end);
bool paste_expand_hint_active(const std::string& draft);
std::string attach_draft_images(const std::string& text);
} // namespace tui
