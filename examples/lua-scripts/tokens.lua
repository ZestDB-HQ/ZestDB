-- Values used once, or replaced: password resets and API keys.
--
-- zest.getdel reads and deletes a key in one step: two clients that send the
-- same token at once cannot both use it. zest.getset stores a value and returns
-- the one it replaced. Scripts have no secure random source: the caller creates
-- the tokens and the keys.
--
--   call reset_request "f3a9" "alice" "900"   -> "sent", valid for 15 minutes
--   call reset_password "f3a9" "<hash>"       -> "alice"
--   call reset_password "f3a9" "<hash>"       -> 600, the token was used
--   call key_rotate "alice" "k2"              -> the previous key, still valid for a minute
--   call key_owner "k2"                       -> "alice"

zest.register_function("reset_request", function(token, user, seconds)
    local ttl = math.tointeger(tonumber(seconds or "900"))
    if token == nil or user == nil or ttl == nil or ttl <= 0 then
        error("usage: call reset_request \"<token>\" \"<user>\" \"<seconds>\"")
    end
    if not zest.setnx("reset:" .. token, user, ttl) then
        error("this token exists already")
    end
    return "sent"
end)

zest.register_function("reset_password", function(token, hash)
    local user = zest.getdel("reset:" .. token)
    if user == nil then
        error("this token is unknown, expired or already used")
    end
    zest.set("password:" .. user, hash)
    return user
end)

local GRACE = 60 -- seconds during which the previous key still works

zest.register_function("key_rotate", function(user, key)
    zest.set("apikey:" .. key, user)
    local previous = zest.getset("apikey-of:" .. user, key)
    if previous ~= nil and previous ~= key then
        zest.expire("apikey:" .. previous, GRACE)
    end
    return previous
end)

zest.register_function("key_owner", function(key)
    return zest.get("apikey:" .. key)
end)
