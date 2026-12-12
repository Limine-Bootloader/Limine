from harness.api import check
from harness.ports import ALL_PORTS
from cases._common import screen_text
from cases.menu import boot_menu, booted_cmdline, menu_entry, tree_menu, wait_menu
from cases.mouse import Pointer, default_mouse

# Where the menu text sits and how its lines line up: interface_anchor,
# interface_align, and the two cell offsets. What the code alone decides is
# [intent]; the values themselves come from CONFIG.md.

NAMES = ('First', 'Collapsed', 'Last')


def placement_menu(globals_=''):
    return tree_menu('timeout: no\n' + globals_)


def entry_spans(scr, names=NAMES):
    """The cells a named entry's ' name ' covers, as (left, right, row)."""
    spans = []
    for name in names:
        hits = scr.find(f' {name} ')
        if not hits:
            return None
        x, y = hits[0]
        spans.append((x, x + len(name) + 1, y))
    return spans


def block(scr, names=NAMES):
    """The text block the named entries cover: leftmost and rightmost column,
    first and last row."""
    spans = entry_spans(scr, names)
    if spans is None:
        return None
    return min(s[0] for s in spans), min(s[2] for s in spans), max(s[1] for s in spans), max(s[2] for s in spans)


def require_block(t, m, desc):
    scr = wait_menu(t, m)
    got = block(scr)
    t.require(got is not None, f'{desc}: the entries are on screen')
    return scr, got


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_anchor(t):
    """interface_anchor places the text block at an edge or a corner of the
    area left by the margins, and center_middle leaves it where it was."""
    _, bare = require_block(t, boot_menu(t, placement_menu()), 'default')
    _, center = require_block(t, boot_menu(t, placement_menu('interface_anchor: center_middle\n')), 'center_middle')
    t.expect_eq(center, bare, '[intent] center_middle is the default placement')

    scr, left_top = require_block(t, boot_menu(t, placement_menu('interface_anchor: left_top\n')), 'left_top')
    t.check(left_top[0] <= 4, f'left_top starts at the left edge ({left_top[0]})')
    t.check(left_top[1] < scr.rows // 4, f'left_top sits near the top ({left_top[1]} of {scr.rows} rows)')

    scr, right_bottom = require_block(t, boot_menu(t, placement_menu('interface_anchor: right_bottom\n')),
                                      'right_bottom')
    t.check(right_bottom[2] >= scr.cols - 8, f'right_bottom ends at the right edge ({right_bottom[2]} of {scr.cols})')
    t.check(right_bottom[3] > scr.rows // 2, f'right_bottom sits low ({right_bottom[3]} of {scr.rows} rows)')

    scr, middle = require_block(t, boot_menu(t, placement_menu('interface_anchor: middle\n')), 'middle')
    t.expect_eq((middle[0], middle[1]), (bare[0], bare[1]), '[intent] interface_anchor: middle keeps the default columns')
    t.check(abs((middle[0] + middle[2]) // 2 - scr.cols // 2) <= 3, 'a centered block is centered across the screen')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_anchor_forms(t):
    """interface_anchor takes its two parts in either order and separated by
    '_', ',', or a space, and an unknown value keeps the default."""
    _, want = require_block(t, boot_menu(t, placement_menu('interface_anchor: left_top\n')), 'left_top')
    for value in ('top_left', 'left,top', 'top,left', 'left top', 'TOP_LEFT'):
        _, got = require_block(t, boot_menu(t, placement_menu(f'interface_anchor: {value}\n')), value)
        t.expect_eq(got, want, f'interface_anchor: {value} reads as left_top')

    _, bare = require_block(t, boot_menu(t, placement_menu()), 'default')
    _, got = require_block(t, boot_menu(t, placement_menu('interface_anchor: sideways_skywards\n')), 'unknown')
    t.expect_eq(got, bare, '[intent] an unknown interface_anchor keeps the default')

    for value in ('right_top', 'top_right', 'right,top'):
        _, want = require_block(t, boot_menu(t, placement_menu('interface_anchor: right_top\n')), 'right_top')
        _, got = require_block(t, boot_menu(t, placement_menu(f'interface_anchor: {value}\n')), value)
        t.expect_eq(got, want, f'interface_anchor: {value} reads as right_top')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_offsets(t):
    """interface_offset_x and interface_offset_y nudge the text block by that
    many cells, negative included, and stop at the edges of the screen."""
    def run(extra):
        return require_block(t, boot_menu(t, placement_menu('interface_anchor: left_top\n' + extra)), extra)

    scr, base = run('')
    _, moved = run('interface_offset_x: 5\n')
    t.expect_eq((moved[0], moved[1]), (base[0] + 5, base[1]), 'interface_offset_x: 5 moves the block 5 cells right')

    _, moved = run('interface_offset_y: 3\n')
    t.expect_eq((moved[0], moved[1]), (base[0], base[1] + 3), 'interface_offset_y: 3 moves the block 3 rows down')

    _, moved = run('interface_offset_x: 5\ninterface_offset_y: 3\n')
    t.expect_eq((moved[0], moved[1]), (base[0] + 5, base[1] + 3), 'both offsets apply together')

    _, moved = run('interface_offset_x: -100\n')
    t.expect_eq(moved[0], base[0], '[intent] a negative offset stops at the left edge')

    scr, moved = run('interface_offset_x: 1000\n')
    t.check(moved[2] >= scr.cols - 8, f'[intent] a large offset stops at the right edge ({moved[2]} of {scr.cols})')

    _, moved = run('interface_offset_y: -100\n')
    t.check(moved[1] <= base[1], '[intent] a negative row offset does not push the block past the top')


LONG_LABEL = ('An entry whose label is far too long to fit on one screen row, so it has to be cut down to fit '
              'the row it is printed on, however wide the terminal happens to be, and a second sentence to make '
              'it longer than any sane terminal width would allow for a menu entry')

# The largest nudge the parser will take that still leaves the clamp some head
# room, and so the one that would overflow the signed addition if the offset
# were applied before bounding it.
LIMIT = '9223372036854775799'


def label_menu(globals_=''):
    return ('timeout: no\n' + globals_
            + menu_entry(1, 'First', 'first')
            + menu_entry(1, LONG_LABEL, 'long')
            + menu_entry(1, 'Shrt', 'shrt'))


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_offset_limit(t):
    """An offset at the parser's limit stops at the edge of the screen instead
    of overflowing the addition and flipping the block across it."""
    scr, far = require_block(t, boot_menu(t, placement_menu(f'interface_anchor: center_top\ninterface_offset_x: {LIMIT}\n')),
                             'x limit')
    t.check(far[2] <= scr.cols - 1, f'a huge x offset keeps the block on screen ({far[2]} of {scr.cols})')
    t.check(far[2] > scr.cols - 8, f'a huge x offset still stops at the right edge ({far[2]} of {scr.cols})')

    scr, low = require_block(t, boot_menu(t, placement_menu(f'interface_anchor: center_middle\ninterface_offset_y: {LIMIT}\n')),
                             'y limit')
    t.check(low[3] <= scr.rows - 1, f'a huge y offset keeps the block on screen ({low[3]} of {scr.rows})')
    t.check(low[3] > scr.rows // 2, f'a huge y offset still stops near the bottom ({low[3]} of {scr.rows})')

    _, near = require_block(t, boot_menu(t, placement_menu(f'interface_anchor: left_top\ninterface_offset_x: -{LIMIT}\n')),
                            'x limit negative')
    t.check(near[0] <= 4, f'a huge negative x offset stops at the left edge ({near[0]})')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_scrolling_arrow(t):
    """A scrolling menu anchored to the bottom keeps a row for the down arrow,
    so that the arrow cannot overwrite the last entry."""
    entries = ''.join(menu_entry(1, f'Entry{i:02d}', f'e{i}') for i in range(80))
    scr = wait_menu(t, boot_menu(t, 'timeout: no\ninterface_anchor: bottom\n' + entries))
    t.check('↓↓↓' in screen_text(scr), 'the menu scrolls')
    arrow = [y for y in range(scr.rows) if '↓↓↓' in scr.row_text(y)]
    t.require(arrow, 'the down arrow is on screen')
    rest = scr.row_text(arrow[0]).replace('↓', '').strip()
    t.expect_eq(rest, '', f'the arrow row holds nothing else ({rest!r})')
    rows = [y for y in range(scr.rows) if any(f' Entry{i:02d} ' in scr.row_text(y) for i in range(80))]
    t.check(rows and rows[-1] < arrow[0], f'the last entry sits above the arrow ({rows[-1]} < {arrow[0]})')


# The countdown is drawn by the same anchor, and on the text mode console the
# cursor moves on when the row is full, so that an erase takes the wrong line.
# It is the last thing the menu draws: only the screen can say whether it went.
@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_countdown_erase(t):
    """[intent] Under a right anchor the countdown ends in the last column, and a
    key that stops it clears the row the message is on, not the one below."""
    # The firmware console is what graphics: no draws on under UEFI, and it is
    # read from the screen, not from the terminal Limine has yet to start.
    firmware = t.port.is_uefi
    menu = ('graphics: no\ntimeout: 30\ninterface_anchor: right_bottom\n'
            + menu_entry(1, 'First', 'first')
            + menu_entry(1, 'Second', 'second'))
    m = boot_menu(t, menu)
    scr = t.wait_text(m, 'Booting automatically in', firmware=firmware)
    rows = [y for y in range(scr.rows) if 'Booting automatically' in scr.row_text(y)]
    t.require(len(rows) == 1, f'the countdown is on one row, not {len(rows)}')

    m.press('z')
    scr = t.wait_screen(m, lambda s: 'Booting automatically' not in screen_text(s),
                        firmware=firmware, desc='countdown cleared')
    text = screen_text(scr)
    t.check('Second' in text and 'First' in text, 'the entries are still on screen')
    t.check(scr.row_text(rows[0]).strip() == '',
            f'the countdown row is blank: {scr.row_text(rows[0])!r}')

# 24 entries on a 37 row screen, with a branding line and the firmware actions
# above them, leave the menu no room to be centered anywhere but the top.
ENTRIES_24 = ''.join(menu_entry(1, f'Entry{i:02d}', f'e{i}') for i in range(24))


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_offset_from_anchor(t):
    """[intent] interface_offset_y counts from the row the anchor puts the menu
    on, so that an offset still moves a menu the header has pushed down."""
    def first_row(offset):
        menu = ('timeout: no\ninterface_resolution: 800x600\ninterface_branding: Brand\n'
                f'interface_anchor: middle\ninterface_offset_y: {offset}\n' + ENTRIES_24)
        scr = wait_menu(t, boot_menu(t, menu))
        return scr.find_one(' Entry00 ')[1], scr

    base, scr = first_row(0)
    t.check(base > 4, f'middle: the header pushes the menu down ({base} of {scr.rows} rows)')
    one, _ = first_row(1)
    two, _ = first_row(2)
    t.expect_eq(one - base, 1, 'interface_offset_y: 1 moves a constrained menu one row down')
    t.expect_eq(two - base, 2, 'interface_offset_y: 2 moves it two rows down')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_full_width_row(t):
    """[intent] A menu too wide for the screen keeps no margin: its rows start in
    the first column and are cut to the last one, so that they cannot wrap."""
    menu = ('timeout: no\ninterface_resolution: 640x480\nterm_margin: 0\ninterface_anchor: left_top\n'
            + menu_entry(1, 'First', 'first')
            + menu_entry(1, LONG_LABEL, 'long')
            + menu_entry(1, 'Shrt', 'shrt'))
    scr = wait_menu(t, boot_menu(t, menu))
    left, top = scr.find_one(' First ')
    t.expect_eq(left, 3, '[intent] the block starts in the first column, past the three decoration cells')
    t.expect_eq(scr.find_one(' Shrt ')[1], top + 2, 'the three entries take three rows, none wrapped')
    long_row = scr.row_text(top + 1)
    t.check(long_row.rstrip().endswith('...'), f'the long label is cut: {long_row.rstrip()[-12:]!r}')
    t.check(len(long_row.rstrip()) >= scr.cols - 2, f'the cut row reaches the right edge ({len(long_row.rstrip())} of {scr.cols})')
