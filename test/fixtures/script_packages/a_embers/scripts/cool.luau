local M = {}

function M.tick(tick)
    for _, ember in ipairs(world.entities("test.ember")) do
        local heat = world.get("test.ember", ember, "heat")
        world.set("test.ember", ember, "heat", math.max(heat - 1, 0))
    end
end

function M.light(tick, entity, heat)
    if not world.add("test.ember", entity) then
        error("nothing to light")
    end
    world.set("test.ember", entity, "heat", heat)
end

return M
