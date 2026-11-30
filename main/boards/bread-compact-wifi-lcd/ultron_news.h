// Ultron news: top headlines from Google News RSS (Chile, Spanish). No API key.
#pragma once

#include <expected>
#include <string>

namespace ultron {

// topic empty -> top stories in Chile; otherwise headlines from the last day about the topic.
// Blocking network call. Returns a numbered list of headlines ("1. Title (Source)").
std::expected<std::string, std::string> FetchNews(const std::string& topic, int count);

}  // namespace ultron
