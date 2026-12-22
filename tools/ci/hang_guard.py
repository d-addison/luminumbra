"""Shared wall-clock limits for Python tests.

A test that bounds a hang (a child process, a thread, a polling loop) must not
fail because the host is busy: a 2-second limit passes on an idle machine and
expires at a load average of 60 although the code under test is correct.
Use ``HANG_GUARD_SECONDS`` for every such limit. It is far above any
healthy run and far below the CI job timeouts, so a real hang still ends the
test within a minute. CMake configure calls (which include compiler discovery) use
``CMAKE_CONFIGURE_GUARD_SECONDS`` instead.

``test_wallclock_waits.py`` enforces ``HANG_GUARD_SECONDS`` for subprocess
helpers, ``communicate`` and ``wait``, and ``MINIMUM_SECONDS`` for ``join``,
``acquire`` and ``result``. A shorter timeout needs a reviewed
``# short-wait: <reason>`` marker, which is correct only where the short
interval is the behaviour under test or paces a polling loop. A cost assertion
(the elapsed time is the property) must count process CPU time
(``time.process_time``) or an operation count instead of wall-clock time.
"""

HANG_GUARD_SECONDS = 60
CMAKE_CONFIGURE_GUARD_SECONDS = 120
MINIMUM_SECONDS = 10
