local M = {}

function M.tick(tick)
    for _, place in ipairs(world.entities("test.breeze")) do
        local gusts = world.get("test.breeze", place, "gusts")
        world.set("test.breeze", place, "gusts", math.min(gusts + 1, 1000000))
    end
end

return M
