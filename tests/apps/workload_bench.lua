-- Steady-state Lua benchmark: 1.5 million calls across 512 closures.
local closures = {}
for i = 1, 512 do
    local mul = (i * 37 + 13) % 251 + 1
    local add = (i * 17 + 7) % 127
    local shift = i % 15 + 1
    closures[i] = function(x)
        local y = (x * mul + add) % 2147483647
        return ((y ~ (y >> shift)) + i) % 2147483647
    end
end

local acc = 1234567
for step = 1, 1500000 do
    local idx = ((acc + step) % 512) + 1
    acc = closures[idx](acc)
end
print(string.format("%08x", acc & 0xffffffff))
