#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Zest {

    /// The tokens of a JSON Pointer (RFC 6901): `/address/city` gives `address`, `city`, and an empty pointer no token,
    /// for the whole document. nullopt if it does not start with `/` or has a `~` not followed by `0` or `1`.
    std::optional<std::vector<std::string>> parseJsonPointer(std::string_view pointer);

    // These work on the text itself, which must be valid JSON: everything the pointer does not reach is kept byte for
    // byte (order of the fields, spacing, numbers too precise for a double).

    /// The text of the value at `path`, or nullopt if there is none.
    std::optional<std::string> jsonGet(std::string_view text, const std::vector<std::string>& path);
    /// `text` with `value` (valid JSON) at `path`: it replaces the current value, adds a field to an object, or appends to
    /// an array when the last token is `-` or its size. nullopt if the parent does not exist or cannot hold it.
    std::optional<std::string> jsonSet(std::string_view text, const std::vector<std::string>& path, std::string_view value);
    /// `text` without the field or array element at `path`, or nullopt if there is none. `path` must not be empty.
    std::optional<std::string> jsonRemove(std::string_view text, const std::vector<std::string>& path);

} // namespace Zest
