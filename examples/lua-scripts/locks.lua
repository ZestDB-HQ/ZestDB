-- A lock shared by several workers, with an expiry so a crashed worker
-- cannot hold it forever.
--
--   call lock_acquire "nightly-report" "worker-1" "300"   -> "acquired"
--   call lock_acquire "nightly-report" "worker-2" "300"   -> "busy:worker-1"
--   call lock_release "nightly-report" "worker-2"         -> "not owner"
--   call lock_release "nightly-report" "worker-1"         -> "released"
--
-- The lock and its expiry are written at once, and delif only removes the lock
-- of its owner. Keep the TTL well above the work duration: past it, another
-- worker can take the lock while the first one is still working.

local PREFIX = "lock:"

zest.register_function("lock_acquire", function(name, owner, ttl)
    local seconds = math.tointeger(tonumber(ttl or "60"))
    if seconds == nil or seconds <= 0 then
        error("the ttl must be a positive number of seconds")
    end
    local key = PREFIX .. name
    if zest.setnx(key, owner, seconds) then
        return "acquired"
    end
    return "busy:" .. (zest.get(key) or "?")
end)

zest.register_function("lock_release", function(name, owner)
    local key = PREFIX .. name
    if zest.delif(key, owner) then
        return "released"
    end
    return zest.exists(key) and "not owner" or "free"
end)

zest.register_function("lock_owner", function(name)
    return zest.get(PREFIX .. name)
end)
