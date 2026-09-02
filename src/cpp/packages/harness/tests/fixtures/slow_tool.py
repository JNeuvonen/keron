#!/usr/bin/env python3
"""Sleeps past any sane timeout, and spawns a child that would outlive a naive kill."""
import subprocess, sys, time
subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
time.sleep(60)
