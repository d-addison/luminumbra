"""The item data checker accepts the shipped files and refuses each kind of fault that the
C++ readers refuse. The first fault is the one that once stopped the whole catalogue from
loading: a recipe that used up food."""
import json
import re
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_item_data as check  # noqa: E402

REPO = Path(__file__).resolve().parents[1]
FILES = (check.ITEMS_PATH, check.COOKING_PATH, check.MAKING_PATH, check.CONTAINERS_PATH)


class ItemDataTest(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir, True)
        for relative in FILES:
            target = self.dir / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(REPO / relative, target)

    def edit(self, relative, change):
        path = self.dir / relative
        document = json.loads(path.read_text(encoding="utf-8"))
        change(document)
        path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")

    def refused(self, relative):
        errors = check.check_root(self.dir)
        self.assertTrue(any(line.startswith(relative) for line in errors), errors)
        return errors

    def recipe(self, document, name):
        return next(row for row in document["recipes"] if row["id"] == name)

    def test_the_shipped_files_are_accepted(self):
        self.assertEqual(check.check_root(REPO), [])

    def test_food_that_a_recipe_uses_up_is_refused(self):
        # What twist-fibre was: garden-greens is raw food, and the C++ reader refuses food.
        self.edit(check.MAKING_PATH, lambda d: self.recipe(d, "twist-fibre")["inputs"][0]
                  .update(item="garden-greens"))
        errors = self.refused(check.MAKING_PATH)
        self.assertIn("garden-greens", " ".join(errors))

    def test_a_recipe_of_something_that_does_not_exist_is_refused(self):
        self.edit(check.MAKING_PATH, lambda d: self.recipe(d, "make-knife")["output"]
                  .update(item="no-such-item"))
        self.refused(check.MAKING_PATH)

    def test_a_tool_that_no_item_is_is_refused(self):
        self.edit(check.MAKING_PATH, lambda d: self.recipe(d, "make-spear").update(tool="weld"))
        self.refused(check.MAKING_PATH)

    def test_amounts_times_and_names_have_limits(self):
        for change in (
            lambda d: self.recipe(d, "make-knife")["inputs"][0].update(count=0),
            lambda d: self.recipe(d, "make-knife")["inputs"][0].update(count=100),
            lambda d: self.recipe(d, "make-knife").update(ticks=0),
            lambda d: self.recipe(d, "make-knife").update(ticks=1801),
            lambda d: self.recipe(d, "make-knife").update(level=4),
            lambda d: self.recipe(d, "make-knife").update(place="forge"),
            lambda d: self.recipe(d, "make-knife").update(id="make-hatchet"),
            lambda d: d["repair"].update(gain=0),
            lambda d: self.recipe(d, "make-knife")["inputs"].append(
                dict(self.recipe(d, "make-knife")["inputs"][0])),
        ):
            with self.subTest(change=change):
                shutil.copyfile(REPO / check.MAKING_PATH, self.dir / check.MAKING_PATH)
                self.edit(check.MAKING_PATH, change)
                self.refused(check.MAKING_PATH)

    def test_a_cooking_dish_must_be_food_in_the_state_that_it_claims(self):
        self.edit(check.COOKING_PATH,
                  lambda d: d["recipes"][0].update(output="raw-fish"))
        self.refused(check.COOKING_PATH)

    def test_two_cooking_recipes_for_the_same_things_are_refused(self):
        def twice(document):
            copy = dict(document["recipes"][0])
            copy["id"] = copy["id"] + "-again"
            document["recipes"].append(copy)
        self.edit(check.COOKING_PATH, twice)
        self.refused(check.COOKING_PATH)

    def test_items_must_be_sorted_whole_and_consistent(self):
        def unsorted(document):
            document["items"][0], document["items"][1] = document["items"][1], document["items"][0]

        def no_keep_time(document):
            dried = next(i for i in document["items"] if i["id"] == "dried-fish")
            del dried["keep_ticks"]

        def no_such_material(document):
            knife = next(i for i in document["items"] if i["id"] == "knife")
            knife["repair_material"] = "nothing"

        def tool_stack(document):
            knife = next(i for i in document["items"] if i["id"] == "knife")
            knife["stack"] = 5

        for change in (unsorted, no_keep_time, no_such_material, tool_stack):
            with self.subTest(change=change.__name__):
                shutil.copyfile(REPO / check.ITEMS_PATH, self.dir / check.ITEMS_PATH)
                self.edit(check.ITEMS_PATH, change)
                self.refused(check.ITEMS_PATH)

    def write_raw(self, relative, replace_text, with_text):
        path = self.dir / relative
        text = path.read_text(encoding="utf-8")
        self.assertIn(replace_text, text)
        path.write_text(text.replace(replace_text, with_text, 1), encoding="utf-8")

    def test_minus_zero_is_refused_as_the_cpp_reader_refuses_it(self):
        self.write_raw(check.ITEMS_PATH, '"payload": 0', '"payload": -0')
        self.assertIn("-0", " ".join(self.refused(check.ITEMS_PATH)))

    def test_half_a_surrogate_pair_is_refused_and_a_whole_pair_is_not(self):
        self.write_raw(check.ITEMS_PATH, '"id": "knife"', '"id": "knife", "render": "\\ud800"')
        self.refused(check.ITEMS_PATH)
        shutil.copyfile(REPO / check.ITEMS_PATH, self.dir / check.ITEMS_PATH)
        with self.assertRaises(check.Refused):
            check.parse_json(b'{"a": "\\udc00x"}')
        self.assertEqual(check.parse_json(b'{"a": "\\ud83d\\ude00"}'), {"a": "\U0001F600"})

    def test_every_limit_is_the_number_in_the_cpp_headers(self):
        """The checker copies numbers that the C++ readers own. Read them from the headers, so
        a change on one side that is not made on the other fails here."""
        game = REPO / "src" / "luminumbra_common"

        def constant(relative, owner, name):
            text = (game / relative).read_text(encoding="utf-8")
            if owner:
                start = text.index(owner)
                text = text[start:]
            found = re.search(r"\b" + name + r"\s*=\s*([0-9'*\s]+?)\s*;", text)
            self.assertIsNotNone(found, f"{name} not found in {relative}")
            value = 1
            for factor in found.group(1).replace("'", "").split("*"):
                value *= int(factor)
            return value

        cat, cook, make = "game/ItemCatalogue.h", "game/CookingTable.h", "game/MakingTable.h"
        pairs = (
            (check.MAX_BYTES, constant(cat, "class ItemCatalogue", "kMaxBytes")),
            (check.MAX_ITEMS, constant(cat, "class ItemCatalogue", "kMaxItems")),
            (check.MAX_STACK, constant("containers/ContainerTypes.h", None, "kMaxStackCount")),
            (check.FOOD_MILLI_MAX, constant(cat, None, "kMaxFoodMilli")),
            (check.COOK_PLACES, constant(cook, None, "kCookPlaces")),
            (check.COOK_INPUTS, constant(cook, None, "kCookInputs")),
            (check.COOK_MAX_SECONDS, constant(cook, None, "kMaxCookSeconds")),
            (check.HEAT_UNITS_PER_SECOND, constant(cook, None, "kHeatUnitsPerSecond")),
            (check.COOK_MAX_FUELS, constant(cook, "class CookingTable", "kMaxFuels")),
            (check.COOK_MAX_RECIPES, constant(cook, "class CookingTable", "kMaxRecipes")),
            (check.LOG_FUEL, constant("systems/FuelBedSystem.h", None, "log_fuel")),
            (check.MAKE_MAX_RECIPES, constant(make, None, "kMaxRecipes")),
            (check.MAKE_MAX_INPUTS, constant(make, None, "kMaxInputs")),
            (check.MAKE_MAX_COUNT, constant(make, None, "kMaxCount")),
            (check.MAKE_MAX_TICKS, constant(make, None, "kMaxTicks")),
        )
        for in_checker, in_header in pairs:
            with self.subTest(value=in_checker):
                self.assertEqual(in_checker, in_header)

    def sources_refused(self):
        errors = check.check_root(self.dir)
        self.assertTrue(any(line.startswith("item sources:") for line in errors), errors)
        return " ".join(errors)

    def test_an_item_that_nothing_gives_is_refused_as_stalk_once_was(self):
        # The data of the earlier round: twist-fibre used stalks, and no recipe, harvest or loot
        # gave a stalk, so no tool could be made in play.
        def stalks(document):
            document["items"].append({"id": "stalk", "mass_g": 60, "volume_ml": 400,
                                      "despawn_after": 18000, "payload": 0, "stack": 10})
            document["items"].sort(key=lambda entry: entry["id"])
        self.edit(check.ITEMS_PATH, stalks)
        self.edit(check.MAKING_PATH, lambda d: self.recipe(d, "twist-fibre")["inputs"][0]
                  .update(item="stalk"))
        message = self.sources_refused()
        self.assertIn("stalk", message)

    def test_a_chain_with_no_start_is_refused_and_loot_starts_it(self):
        self.edit(check.CONTAINERS_PATH, lambda d: d["places"][0]["loot"]
                  .__setitem__(slice(None), [e for e in d["places"][0]["loot"]
                                             if e["item"] != "log"]))
        self.assertIn("log", self.sources_refused())

    def test_a_tool_that_nothing_gives_is_refused(self):
        self.edit(check.MAKING_PATH, lambda d: d["recipes"]
                  .__setitem__(slice(None), [r for r in d["recipes"] if r["id"] != "make-knife"]))
        self.assertIn("cut", self.sources_refused())

    def test_a_tool_that_is_needed_to_make_itself_is_refused(self):
        # Without peeling by hand, bark needs a knife and the knife needs bark.
        self.edit(check.MAKING_PATH, lambda d: d["recipes"]
                  .__setitem__(slice(None), [r for r in d["recipes"] if r["id"] != "peel-stick"]))
        self.assertIn("bark-strip", self.sources_refused())

    def test_an_exception_that_is_no_longer_needed_is_refused(self):
        saved = dict(check.NO_SOURCE_YET)
        self.addCleanup(lambda: (check.NO_SOURCE_YET.clear(), check.NO_SOURCE_YET.update(saved)))
        check.NO_SOURCE_YET["stone"] = "has loot, so this must be refused"
        self.assertIn("stone", self.sources_refused())

    def test_the_harvest_items_are_the_ones_in_the_cpp_harvest(self):
        text = (REPO / "src" / "luminumbra_common" / "game" / "HarvestItems.cpp").read_text(
            encoding="utf-8")
        found = re.findall(r'FindByName\(tree \? "([a-z-]+)" : "([a-z-]+)"\)', text)
        self.assertEqual(len(found), 1)
        self.assertEqual(sorted(found[0]), sorted(check.HARVEST_ITEMS))


if __name__ == "__main__":
    unittest.main()
