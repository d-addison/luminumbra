"""The item data checker accepts the shipped files and refuses each kind of fault that the
C++ readers refuse. The first fault is the one that once stopped the whole catalogue from
loading: a recipe that used up food."""
import json
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_item_data as check  # noqa: E402

REPO = Path(__file__).resolve().parents[1]
FILES = (check.ITEMS_PATH, check.COOKING_PATH, check.MAKING_PATH)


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


if __name__ == "__main__":
    unittest.main()
