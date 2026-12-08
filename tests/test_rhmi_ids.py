#!/usr/bin/env python3
"""Verify that hmiapp/EntryCarPlay.xml assigns unique RHMI IDs and matches hold_machine.hpp.

iDrive keeps one object per ID in a plugin XML description: if an action shares its ID with a
model or component, presses on that control never reach the plugin (EntryNav2-AA #339).
Legacy states 12 (Help) and 13 (blank hold state) share their IDs with models 12 and 13 and
are the only allowed exception.
"""

import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
XML = ROOT / "hmiapp/EntryCarPlay.xml"
IDS = ROOT / "include/carplay/platform/hold_machine.hpp"
VERSION_FILE = ROOT / "VERSION"
STATES_SHARED_WITH_MODELS = {12, 13}


def ids_by_kind(root):
    kinds = {"action": [], "model": [], "event": [], "state": [], "component": []}
    for parent_tag, kind in (("actions", "action"), ("models", "model"), ("events", "event"), ("hmiStates", "state")):
        for parent in root.iter(parent_tag):
            kinds[kind] += [int(child.get("id")) for child in parent]
    for button in root.iter("entryButton"):
        kinds["component"].append(int(button.get("id")))
    for parent in root.iter("components"):
        kinds["component"] += [int(child.get("id")) for child in parent]
    return kinds


def main():
    root = ET.parse(XML).getroot()
    kinds = ids_by_kind(root)
    errors = []

    for kind, ids in kinds.items():
        twice = sorted({i for i in ids if ids.count(i) > 1})
        if twice:
            errors.append(f"{kind} ids given twice: {twice}")

    names = list(kinds)
    for n, a in enumerate(names):
        for b in names[n + 1 :]:
            shared = set(kinds[a]) & set(kinds[b])
            if {a, b} == {"model", "state"}:
                shared -= STATES_SHARED_WITH_MODELS
            if shared:
                errors.append(f"{a} and {b} share ids {sorted(shared)}: iDrive keeps only one object per id")

    # Parse `namespace rhmi` constants in include/carplay/platform/hold_machine.hpp
    hdr_text = IDS.read_text(encoding="utf-8")
    m_ns = re.search(r"namespace rhmi\s*\{(.*?)\}\s*//\s*namespace rhmi", hdr_text, re.S)
    if not m_ns:
        errors.append("could not find namespace rhmi in hold_machine.hpp")
        constants = {}
    else:
        constants = dict(re.findall(r"static const unsigned (k\w+) = (\d+)U?;", m_ns.group(1)))

    wanted = {
        "action": {k for k in constants if k.startswith("kAct")},
        "model": {k for k in constants if k.endswith("Model")},
        "event": {k for k in constants if k.startswith("kEv")},
        "state": {k for k in constants if k.endswith("State")},
        "component": {k for k in constants if k.endswith("Button")},
    }
    for kind, names_of_kind in wanted.items():
        for name in sorted(names_of_kind):
            if int(constants[name]) not in kinds[kind]:
                errors.append(f"hold_machine.hpp {name} = {constants[name]}: no such {kind} in EntryCarPlay.xml")

    actions = {int(constants[k]) for k in wanted["action"]}
    raw = {int(a.get("id")) for a in root.iter("raAction")}
    if raw != actions:
        errors.append(f"raActions {sorted(raw)} in EntryCarPlay.xml != hold_machine.hpp {sorted(actions)}")

    # Ensure Help state title version stays synchronized with VERSION.
    expected_version = VERSION_FILE.read_text(encoding="utf-8").strip()
    help_states = [s for s in root.iter("hmiState") if s.get("id") == "12"]
    if not help_states:
        errors.append("missing Help hmiState id=12 in EntryCarPlay.xml")
    else:
        help_text = help_states[0].get("text", "")
        expected_help = f"Help - {expected_version}"
        if help_text != expected_help:
            errors.append(f"Help state text is {help_text!r}, expected {expected_help!r}")

    if errors:
        for e in errors:
            print("FAIL rhmi ids:", e)
        return 1

    total = sum(len(v) for v in kinds.values())
    print(f"PASS rhmi ids: {total} ids in EntryCarPlay.xml, none shared except states 12/13, constants & Help version match")
    return 0


if __name__ == "__main__":
    sys.exit(main())
