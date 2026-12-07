import os

from harness.api import check
from harness.env import SRCDIR

# Some harnesses read no more than 32KiB of an agent's instructions and drop
# the rest. AGENTS.md has them inline CONTRIBUTING.md, through whichever of
# its include lines they understand.
INSTRUCTIONS_MAX = 32 * 1024


@check(ports=['bios'], tags=['ci'])
def agents_instructions_fit(t):
    """AGENTS.md and the CONTRIBUTING.md it includes fit together in the 32KiB
    of them that some harnesses read."""
    agents = os.path.join(SRCDIR, 'AGENTS.md')
    if not os.path.exists(agents):
        t.skip('this tree has no AGENTS.md')
    size = os.path.getsize(agents) + os.path.getsize(os.path.join(SRCDIR, 'CONTRIBUTING.md'))
    t.check(size <= INSTRUCTIONS_MAX,
            f'AGENTS.md and CONTRIBUTING.md are {size} bytes together, past {INSTRUCTIONS_MAX}')
