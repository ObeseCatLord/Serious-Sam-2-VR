#!/usr/bin/env python3
"""Every VR option the game reads must reach a running game.

The host's options panel writes SS2VR.user.ini; the game applies it in
pollSettingsFile. An option missing there changes on the panel and nowhere else.
"""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# Applied by the host itself, or marked as needing a restart on the panel.
HOST_ONLY = {'renderScale', 'foveation', 'fireHaptic', 'damageHaptic', 'menuDistance', 'menuWidth'}
RESTART = {'spatialAudio'}


def function(text, signature):
    start = text.index(signature)
    return text[start:text.index('\n}\n', start)]


def missing(options, engine):
    changed = function(options, 'inline bool changeOption(')
    reloaded = {m.split('.')[0] for m in re.findall(r'settings\.(\w+)\s*=\s*fresh\.\1\b',
                                                    function(engine, 'static void pollSettingsFile()'))}
    wanted = {m for m in re.findall(r'\bsettings\.(\w+)', changed)}
    assert len(wanted) > 20, 'options not recognized'
    return wanted - reloaded - HOST_ONLY - RESTART


options = (ROOT/'src/common/options_model.hpp').read_text()
engine = (ROOT/'src/game/engine.cpp').read_text()
assert not missing(options, engine), f'VR options never applied in game: {sorted(missing(options, engine))}'
for name in ('cockpit', 'flightStick', 'vehicleEyeAim', 'lasers'):
    line = f'    settings.{name} = fresh.{name};\n'
    assert engine.count(line) == 1
    assert missing(options, engine.replace(line, '')) == {name}, name
print('options reload checks passed')
