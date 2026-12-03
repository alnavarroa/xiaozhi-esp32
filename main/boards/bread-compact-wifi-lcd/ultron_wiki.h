// Ultron Wikipedia lookup (Spanish), free and keyless: facts about people, places,
// history, science and definitions.
#pragma once

#include <expected>
#include <string>

namespace ultron {

// Blocking network call. Returns "Title: summary" (plain text, a few paragraphs at most).
std::expected<std::string, std::string> SearchWikipedia(const std::string& query);

}  // namespace ultron
