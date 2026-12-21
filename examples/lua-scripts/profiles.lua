-- User profiles in one JSON value, changed one field at a time.
--
-- zest.jget, zest.jset and zest.jdel work on a part of a JSON value, found by a
-- JSON Pointer (/settings/theme, /tags/0). The rest is left as it is, and two
-- clients that change different fields lose nothing.
--
--   call profile_create "ada" "Ada Lovelace"      -> "created"
--   call profile_set "ada" "theme" "\"dark\""     -> "saved" (the value is JSON)
--   call profile_get "ada" "theme"                -> "dark", with its quotes
--   call profile_tag "ada" "admin"                -> "saved"
--   call profile_unset "ada" "theme"              -> "removed"
--   g profile:ada                                 -> {"name":"Ada Lovelace","settings":{},"tags":["admin"]}

local PREFIX = "profile:"

-- A Lua string as a JSON one
local function json_string(text)
    local escaped = text:gsub('[%c"\\]', function(c)
        return string.format("\\u%04x", c:byte())
    end)
    return '"' .. escaped .. '"'
end

-- The pointer to a setting: ~ and / have a meaning in a JSON Pointer
local function setting(name)
    return "/settings/" .. name:gsub("~", "~0"):gsub("/", "~1")
end

zest.register_function("profile_create", function(user, name)
    local document = string.format('{"name":%s,"settings":{},"tags":[]}', json_string(name))
    return zest.setnx(PREFIX .. user, document) and "created" or "exists already"
end)

zest.register_function("profile_set", function(user, name, value)
    if not zest.jset(PREFIX .. user, setting(name), value) then
        error("no profile for " .. user)
    end
    return "saved"
end)

zest.register_function("profile_get", function(user, name)
    return zest.jget(PREFIX .. user, setting(name))
end)

zest.register_function("profile_unset", function(user, name)
    return zest.jdel(PREFIX .. user, setting(name)) and "removed" or "not set"
end)

-- "/tags/-" is the end of the array
zest.register_function("profile_tag", function(user, tag)
    if not zest.jset(PREFIX .. user, "/tags/-", json_string(tag)) then
        error("no profile for " .. user)
    end
    return "saved"
end)
