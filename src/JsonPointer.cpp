#include "JsonPointer.hpp"

#include <algorithm>

#include "lib/json.hpp"

namespace Zest {

    using json = nlohmann::json;

    namespace {

        size_t skipBlanks(std::string_view text, size_t pos) {
            return std::min(text.find_first_not_of(" \t\r\n", pos), text.size());
        }

        /// The position after the string that opens at `pos`.
        size_t skipString(std::string_view text, size_t pos) {
            for (pos++; text[pos] != '"'; pos++) {
                if (text[pos] == '\\') {
                    pos++;
                }
            }
            return pos + 1;
        }

        /// The position after the value that starts at `pos`.
        size_t skipValue(std::string_view text, size_t pos) {
            if (text[pos] == '"') {
                return skipString(text, pos);
            }
            if (text[pos] != '{' && text[pos] != '[') {
                return std::min(text.find_first_of(" \t\r\n,]}", pos), text.size());
            }
            size_t depth = 0;
            do {
                const char c = text[pos];
                if (c == '"') {
                    pos = skipString(text, pos);
                    continue;
                }
                if (c == '{' || c == '[') {
                    depth++;
                } else if (c == '}' || c == ']') {
                    depth--;
                }
                pos++;
            } while (depth > 0);
            return pos;
        }

        /// Where a path leads in a text.
        struct Place {
            bool found = true;
            size_t begin = 0; // the value
            size_t end = 0;
            size_t item = 0; // where its parent's entry starts: the field name, or the array element itself
            // The parent, filled even when the last token was not found
            bool inObject = false;
            size_t count = 0; // its entries
            size_t close = 0; // its closing bracket
        };

        /// nullopt if the parent of the last token does not exist, or is neither an object nor an array.
        std::optional<Place> locate(std::string_view text, const std::vector<std::string>& path) {
            Place place;
            place.begin = skipBlanks(text, text.starts_with("\xEF\xBB\xBF") ? 3 : 0); // the parser accepts a BOM
            place.end = skipValue(text, place.begin);
            for (const std::string& token : path) {
                if (!place.found || (text[place.begin] != '{' && text[place.begin] != '[')) {
                    return std::nullopt;
                }
                place.inObject = text[place.begin] == '{';
                place.found = false;
                place.count = 0;
                size_t pos = skipBlanks(text, place.begin + 1);
                while (text[pos] != '}' && text[pos] != ']') {
                    if (text[pos] == ',') {
                        pos = skipBlanks(text, pos + 1);
                    }
                    const size_t item = pos;
                    bool matches = false;
                    if (place.inObject) {
                        const size_t nameEnd = skipString(text, pos);
                        const std::string_view name = text.substr(pos, nameEnd - pos);
                        matches = name.find('\\') == std::string_view::npos ? name.substr(1, name.size() - 2) == token : json::parse(name).get<std::string>() == token;
                        pos = skipBlanks(text, skipBlanks(text, nameEnd) + 1); // past the colon
                    } else {
                        matches = token == std::to_string(place.count);
                    }
                    const size_t end = skipValue(text, pos);
                    if (matches) { // the last one wins if a field is there twice, as in most parsers
                        place.found = true;
                        place.item = item;
                        place.begin = pos;
                        place.end = end;
                    }
                    place.count++;
                    pos = skipBlanks(text, end);
                }
                place.close = pos;
            }
            return place;
        }

    } // namespace

    std::optional<std::vector<std::string>> parseJsonPointer(std::string_view pointer) {
        std::vector<std::string> tokens;
        if (!pointer.empty() && pointer.front() != '/') {
            return std::nullopt;
        }
        for (size_t i = 0; i < pointer.size(); i++) {
            if (pointer[i] == '/') {
                tokens.emplace_back();
            } else if (pointer[i] != '~') {
                tokens.back() += pointer[i];
            } else if (i++; i < pointer.size() && (pointer[i] == '0' || pointer[i] == '1')) {
                tokens.back() += pointer[i] == '0' ? '~' : '/';
            } else {
                return std::nullopt;
            }
        }
        return tokens;
    }

    std::optional<std::string> jsonGet(std::string_view text, const std::vector<std::string>& path) {
        const std::optional<Place> place = locate(text, path);
        if (!place || !place->found) {
            return std::nullopt;
        }
        return std::string(text.substr(place->begin, place->end - place->begin));
    }

    std::optional<std::string> jsonSet(std::string_view text, const std::vector<std::string>& path, std::string_view value) {
        const std::optional<Place> place = locate(text, path);
        if (!place) {
            return std::nullopt;
        }
        std::string out(text);
        if (place->found) {
            return out.replace(place->begin, place->end - place->begin, value);
        }
        std::string added = place->count > 0 ? "," : "";
        if (place->inObject) {
            added += json(path.back()).dump(-1, ' ', false, json::error_handler_t::replace) + ":";
        } else if (path.back() != "-" && path.back() != std::to_string(place->count)) {
            return std::nullopt;
        }
        return out.insert(place->close, added.append(value));
    }

    std::optional<std::string> jsonRemove(std::string_view text, const std::vector<std::string>& path) {
        const std::optional<Place> place = locate(text, path);
        if (!place || !place->found) {
            return std::nullopt;
        }
        // One of the commas around the entry goes with it: the next one, or the previous one for the last entry
        size_t from = place->item;
        size_t to = place->end;
        if (const size_t next = skipBlanks(text, to); text[next] == ',') {
            to = skipBlanks(text, next + 1);
        } else if (place->count > 1) {
            from = text.rfind(',', from);
        }
        std::string out(text);
        return out.erase(from, to - from);
    }

} // namespace Zest
