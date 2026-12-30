#!/usr/bin/env python3
"""Put a program in the board's SRAM and start it. Flash is not touched.  load.py ELF"""
import os
import sys

from pyocd.core.helpers import ConnectHelper

import livepoll

_, segments, entry = livepoll.read_elf(sys.argv[1])
session = ConnectHelper.session_with_chosen_probe(
    unique_id=os.environ.get("BMDEBUG_PROBE"), blocking=False, target_override="mcxn947vdf", connect_mode="attach", options={"resume_on_disconnect": False})
if session is None:
    sys.exit("no debug probe found")
with session:
    livepoll.load_and_run(session.target, session.target.cores[0], segments, entry)
print("running")
