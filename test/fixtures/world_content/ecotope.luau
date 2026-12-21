local rules = {}
rules[2] = ecotope.rule {
    pool = "logs", pass = 2, attempts = 8, density = 3 / 4,
    writes = { "near:log" },
}
rules[1] = ecotope.rule {
    pool = "mushrooms", pass = 4, attempts = 40, density = 1,
    requires = { { radius_m = 3, field = "near:log" } },
}

return ecotope.file {
    id = "deadwood", tier = "sim_data", kit_id = "atlas",
    ecotopes = {
        {
            id = "forest_floor", channel = 3, biome = "woodland",
            cultures = { "forest" }, rules = rules,
        },
    },
}
