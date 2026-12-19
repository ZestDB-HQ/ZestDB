-- Procedures: several operations in one round trip, with a transaction.
--
-- Balances are integers in cents under balance:<account>. A transfer changes
-- both accounts and writes its ledger entry in one zest.multi: they all happen,
-- or none, even if the server crashes. It checks that the balances are still the
-- ones it read, and starts over if another client changed one meanwhile.
--
--   call deposit "alice" "10000"            -> "10000"
--   call transfer "alice" "bob" "2500"      -> "1" (the ledger entry id)
--   call balance "alice"                    -> "7500"
--   call transfer "alice" "bob" "999999"    -> 600, nothing changed
--   s balance:alice "-5"                    -> 603, a balance is never negative

local BALANCE = "balance:"

local function cents(text)
    local n = math.tointeger(tonumber(text))
    if n == nil or n <= 0 then
        error("the amount must be a positive whole number of cents")
    end
    return n
end

-- The balance as it is stored (nil for a new account), and as a number
local function read(account)
    local stored = zest.get(BALANCE .. account)
    return stored, math.tointeger(tonumber(stored or "0"))
end

-- Guards direct writes (s / setnx / cas). incr is not covered: the procedures check it.
zest.register_trigger{
    name = "balance_not_negative", phase = "before", event = "set", mode = "sw", pattern = BALANCE,
    fn = function(key, value)
        local n = math.tointeger(tonumber(value))
        if n == nil or n < 0 then
            error(key .. " must be a whole number >= 0")
        end
        return tostring(n)
    end,
}

zest.register_function("deposit", function(account, amount)
    return zest.incr(BALANCE .. account, cents(amount))
end)

zest.register_function("withdraw", function(account, amount)
    local n = cents(amount)
    local stored, balance
    repeat
        stored, balance = read(account)
        if balance < n then
            error("insufficient funds")
        end
    until zest.cas(BALANCE .. account, stored, tostring(balance - n))
    return balance - n
end)

zest.register_function("transfer", function(from, to, amount)
    local n = cents(amount)
    if from == to then
        error("cannot transfer to the same account")
    end
    local id
    repeat
        local from_stored, from_balance = read(from)
        local to_stored, to_balance = read(to)
        if from_balance < n then
            error("insufficient funds")
        end
        id = id or zest.incr("ledger:next")
        local done = zest.multi({
            { "check", BALANCE .. from, from_stored },
            { "check", BALANCE .. to, to_stored },
            { "set", BALANCE .. from, tostring(from_balance - n) },
            { "set", BALANCE .. to, tostring(to_balance + n) },
            { "set", "ledger:" .. id, string.format("%s>%s:%d", from, to, n) },
        })
    until done
    return id
end)

zest.register_function("balance", function(account)
    return zest.get(BALANCE .. account) or "0"
end)
