"""LANM character kit profile. Includes the publisher's power and cue conventions."""

from item_actions import action_set_rule
from item_geometry import require
from item_resources import resource

__all__ = ("action_set_rule", "allow_external", "circuit", "conditions",
           "registration_fields", "resource")

registration_fields = ("power",)


def conditions(check):
    c = check.c
    for mode, names in c["power"].items():
        check.focus(check.name, "power."+mode)
        check.names([k for k, a in c["actions"].items() if a["cell"] == mode], names)


def allow_external(action):
    return action["cell"] != "powered"


def circuit(action, source):
    require(action["cell"] == "powered" and source["kind"] == "light",
            "electrical ignition requires power and a heat light")
