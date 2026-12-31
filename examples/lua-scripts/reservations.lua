-- Stock held for a cart, and given back when the hold expires.
--
-- hold:<cart> only carries the TTL. The value of an expired key is gone, so what
-- to give back is in held:<cart>, a JSON document without a TTL:
--   {"item":"chair","quantity":2,"since":1767225600000}
-- An "expire" trigger does not run while the server is stopped: a scheduled
-- function looks every hour for the holds it missed.
--
--   call hold "cart-1" "chair" "2" "600"   -> "held" for 10 minutes, or "out of stock"
--   call hold_confirm "cart-1"             -> "confirmed": the stock is not given back
--   call holds_sweep                       -> runs the hourly check now

zest.register_function("hold", function(cart, item, quantity, seconds)
    local n = math.tointeger(tonumber(quantity))
    local ttl = math.tointeger(tonumber(seconds or "600"))
    if n == nil or n <= 0 or ttl == nil or ttl <= 0 then
        error("usage: call hold \"<cart>\" \"<item>\" \"<quantity>\" \"<seconds>\"")
    end
    if zest.exists("held:" .. cart) then
        error("this cart already holds something")
    end
    local document = zest.json_encode({ item = item, quantity = n, since = zest.now() })
    local done
    repeat
        local stock = zest.get("stock:" .. item) or "0"
        if tonumber(stock) < n then
            return "out of stock"
        end
        done = zest.multi({
            { "check", "stock:" .. item, stock },
            { "setnx", "held:" .. cart, document },
            { "incr", "stock:" .. item, -n },
            { "set", "hold:" .. cart, "", ttl },
        })
    until done or zest.exists("held:" .. cart) -- nil: the stock or the cart changed meanwhile
    return done and "held" or error("this cart already holds something")
end)

zest.register_function("hold_confirm", function(cart)
    if not zest.exists("hold:" .. cart) or not zest.getdel("held:" .. cart) then
        error("this hold has expired")
    end
    zest.del("hold:" .. cart)
    return "confirmed"
end)

-- delif: if the cart was confirmed or released meanwhile, the stock is not given back a second time
local function release(cart)
    local document = zest.get("held:" .. cart)
    if document == nil or zest.exists("hold:" .. cart) or not zest.delif("held:" .. cart, document) then
        return 0
    end
    local held = zest.json_decode(document)
    zest.incr("stock:" .. held.item, held.quantity)
    return 1
end

zest.register_trigger{
    name = "hold_expired", phase = "after", event = "expire", mode = "sw", pattern = "hold:",
    fn = function(key)
        release(key:sub(#"hold:" + 1))
    end,
}

zest.register_schedule("holds_sweep", 3600, function()
    local released = 0
    for _, key in ipairs(zest.keys("sw", "held:")) do
        released = released + release(key:sub(#"held:" + 1))
    end
    return released
end)
