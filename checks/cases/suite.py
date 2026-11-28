import time

from harness.api import check

# The suite's own workings.


@check(ports=['bios'], tags=['suite'], timeout=120)
def budget_per_machine(t):
    """A check's budget restarts with each machine it starts, so that one
    starting many on a slow host is not stopped as hung [intent]."""
    t.deadline = time.monotonic() + 30
    t.machine(start=False)
    left = t.deadline - time.monotonic()
    t.check(left > 90 * t.port.timeout_scale, f'budget left once a machine started: {left:.0f}s')
