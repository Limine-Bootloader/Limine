from harness.api import check
from harness.media import HostFile
from harness.ports import ALL_PORTS, UEFI_PORTS
from harness.screen import Font
from cases._common import screen_text
from cases.menu import boot_menu, booted_cmdline, menu_entry, tree_menu, wait_menu
from cases.mouse import Pointer, default_mouse

# Menu text placement. Expectations marked [intent] come from the code,
# the options themselves from CONFIG.md.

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


# A label of East Asian wide characters: each one is drawn two cells wide, so
# the label is twice as wide as its character count says.
WIDE_LABEL = '界' * 80


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_wide_label(t):
    """[intent] A double-width character takes two cells, so a label made of them
    is cut to the row like any other, and the entries below keep the rows the
    mouse hit test counts on: a click still boots the entry under it."""
    click_below_label(t, WIDE_LABEL, 'interface_resolution: 640x480\n')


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
    """[intent] A menu too wide for the screen keeps its one-cell margin and is
    cut to the last column, so that its rows cannot wrap."""
    menu = ('timeout: no\ninterface_resolution: 640x480\nterm_margin: 0\ninterface_anchor: left_top\n'
            + menu_entry(1, 'First', 'first')
            + menu_entry(1, LONG_LABEL, 'long')
            + menu_entry(1, 'Shrt', 'shrt'))
    scr = wait_menu(t, boot_menu(t, menu))
    left, top = scr.find_one(' First ')
    t.expect_eq(left, 4, '[intent] the block keeps its one-cell margin, past the three decoration cells')
    t.expect_eq(scr.find_one(' Shrt ')[1], top + 2, 'the three entries take three rows, none wrapped')
    long_row = scr.row_text(top + 1)
    t.check(long_row.rstrip().endswith('...'), f'the long label is cut: {long_row.rstrip()[-12:]!r}')
    t.check(len(long_row.rstrip()) >= scr.cols - 2, f'the cut row reaches the right edge ({len(long_row.rstrip())} of {scr.cols})')


def click_below_label(t, label, globals_='', firmware=False, expected=None):
    mouse = default_mouse(t)
    menu = ('timeout: no\n' + globals_
            + menu_entry(1, 'First', 'first')
            + menu_entry(1, label, 'long')
            + menu_entry(1, 'Short', 'short')
            + menu_entry(1, 'Second', 'second'))
    m = boot_menu(t, menu, mouse=mouse)
    scr = t.wait_text(m, 'ARROWS', firmware=firmware)
    rows = [scr.find_one(f' {name} ')[1] for name in ('First', 'Short', 'Second')]
    t.expect_eq([rows[1] - rows[0], rows[2] - rows[1]], [2, 1],
                '[intent] four entries occupy four consecutive rows')
    if expected is not None:
        t.check(expected in scr.row_text(rows[0] + 1), 'the expected label is visible on one row')
    click_entry(t, m, scr, mouse, 'Short', firmware)


def click_entry(t, m, scr, mouse, name, firmware=False):
    p = Pointer(t, m, scr, mouse)
    if firmware:
        # Limine's fallback terminal is 80x24, even when the firmware's
        # framebuffer and the screenshot decoder expose a larger grid.
        p.cols, p.rows = 80, 24
    p.park(p.point_at(scr, name))
    p.point_at(scr, name)
    m.mouse_click()
    t.expect_eq(booted_cmdline(t, m), name.lower(), f'clicking {name} boots that entry')
    m.stop()


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_expand(t):
    """Recalculate the clickable rows when expanding a directory changes the block."""
    mouse = default_mouse(t)
    menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: right_bottom\n'
            + menu_entry(1, 'Dir')
            + menu_entry(2, '界\t' + 'A' * 74, 'long')
            + menu_entry(2, 'Child', 'child')
            + menu_entry(1, 'Other', 'other'))
    m = boot_menu(t, menu, mouse=mouse)
    wait_menu(t, m)
    m.press('ret')
    scr = t.wait_text(m, 'Child')
    t.expect_eq(scr.find_one(' Child ')[1] - scr.find_one(' Dir ')[1], 2, 'the long child fits')
    click_entry(t, m, scr, mouse, 'Child')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_default_center(t):
    """[intent] The name is centered, with the marker to its left."""
    for resolution in ('640x480', '800x600'):
        menu = f'timeout: no\ninterface_resolution: {resolution}\n' + menu_entry(1, 'First', 'first')
        scr = wait_menu(t, boot_menu(t, menu))
        t.expect_eq(scr.find_one('First')[0], (scr.cols - len('First')) // 2, 'center the name')


@check(ports=UEFI_PORTS, tags=['menu'])
def menu_placement_text_console_rows(t):
    """[intent] Filling the last console column, whether by fitting or clipping
    a label, keeps the next entry on the next row, not two rows down."""
    for length in (75, 76):
        expected = 'A' * 75 if length == 75 else 'A' * 71 + '...'
        click_below_label(t, 'A' * length, 'graphics: no\n', firmware=True, expected=expected)


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_tab_label(t):
    """[intent] A tab advances from the label's actual column to the next tab
    stop, and clipping it keeps the mouse hit test on the rendered rows."""
    for length in (56, 63, 64):
        expected = 'Z' * 56 if length == 56 else '...'
        click_below_label(t, 'A\t' + 'Z' * length, 'interface_resolution: 640x480\n', expected=expected)


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_near_width_offset(t):
    """[intent] Decorations are included once in the width, leaving room for a
    small X offset when the rendered row is narrower than the screen."""
    name = 'A' * 63

    def position(offset):
        menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: left_top\n'
                f'interface_offset_x: {offset}\n' + menu_entry(1, name, 'long'))
        scr = wait_menu(t, boot_menu(t, menu))
        t.expect_eq(scr.cols, 71, 'the test exercises a 71-column screen')
        return scr.find_one(name)[0]

    t.expect_eq(position(1), position(0) + 1, 'one free column permits a one-cell offset')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_default_margin(t):
    """[intent] An overlong expanded tree retains its default one-cell margin."""
    menu = ('timeout: no\ninterface_resolution: 640x480\n'
            + menu_entry(1, '+Dir')
            + menu_entry(2, 'A' * 95, 'long')
            + menu_entry(1, 'Short', 'short'))
    scr = wait_menu(t, boot_menu(t, menu))
    t.expect_eq(scr.find_one('[-]')[0], 1, 'the default tree keeps its left margin')
    directory_row = scr.find_one('[-]')[1]
    t.expect_eq(scr.find_one(' Short ')[1], directory_row + 2, 'the child stays on one row')


@check(ports=UEFI_PORTS, tags=['menu'])
def menu_placement_exact_help_row(t):
    """[intent] A help line exactly as wide as the console occupies one row,
    starting in column zero without dropping its last character."""
    from cases.uefi import probe_file

    menu = ('timeout: no\ninterface_resolution: 640x480\nterm_font_spacing: 5\n'
            + menu_entry(1, 'Only', 'only'))
    m = boot_menu(t, menu, files={'/' + t.port.shell_name: HostFile(probe_file(t))})
    scr = t.wait_text(m, 'ARROWS', font=Font(spacing=5))
    help_text = 'S Firmware Setup    U UEFI Shell    B Blank Entry'
    t.expect_eq(scr.cols, 49, 'the console is 49 columns wide')
    t.require(scr.find(help_text), 'the entire help line is present on one row')
    t.expect_eq(scr.find_one(help_text)[0], 0, 'the exact-fit help line starts in column zero')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_exact_label(t):
    """All 66 letters and five decoration cells fit on a 71-column row."""
    name = 'A' * 66
    menu = ('timeout: no\ninterface_resolution: 640x480\n'
            + menu_entry(1, name, 'full') + menu_entry(1, 'Next', 'next'))
    scr = wait_menu(t, boot_menu(t, menu))
    t.expect_eq(scr.cols, 71, 'the name fills the row')
    row = scr.find_one(' Next ')[1] - 1
    t.expect_eq(scr.row_text(row).strip(), name, 'an exact fit keeps every letter')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_narrow_labels(t):
    """Deep branches leave room for two letters but no ellipsis."""
    for depth in (16, 17, 18):
        menu = ('timeout: no\ninterface_resolution: 640x480\nterm_font_spacing: 8\n'
                f'default_entry: {depth + 2}\n'
                + ''.join(menu_entry(i, '+D') for i in range(1, depth + 1))
                + menu_entry(depth + 1, 'Alpha', 'alpha') + menu_entry(depth + 1, 'Beta', 'beta'))
        m = boot_menu(t, menu)
        scr = t.wait_text(m, 'ARROWS', font=Font(spacing=8))
        parents = scr.find('[-]')
        t.require(parents, 'expanded parents are visible')
        if depth == 16:
            t.expect_eq(len(parents), depth, 'all parents are expanded')
        row = parents[-1][1]
        for offset, prefix in ((1, 'Al'), (2, 'Be')):
            t.check(scr.row_text(row + offset).rstrip().endswith(prefix), f'{prefix} fits at depth {depth}')
        m.press('ret')
        t.expect_eq(booted_cmdline(t, m), 'beta', 'the last visible child boots')
        m.stop()


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_single_cell(t):
    """One-letter entries keep the whole branch when the row fits exactly."""
    for depth in (0, 1, 3):
        menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: right_top\n'
                + ''.join(menu_entry(i, '+D') for i in range(1, depth + 1))
                + menu_entry(depth + 1, 'X', 'x') + menu_entry(depth + 1, 'Y', 'y'))
        m = boot_menu(t, menu)
        scr = wait_menu(t, m)
        for name in ('X', 'Y'):
            t.expect_eq(scr.find_one(f' {name} ')[0], scr.cols - 3, 'one cell between the two blanks')
        m.stop()


@check(ports=UEFI_PORTS, tags=['menu'])
def menu_placement_editor_branding(t):
    """A full branding row leaves the last line of the editor visible."""
    menu = ('timeout: no\ngraphics: no\ninterface_anchor: right\ninterface_branding: Brand\n'
            + menu_entry(1, 'Only', 'only')
            + ''.join(f'    comment: Line{i:02d}\n' for i in range(4, 18)))
    m = boot_menu(t, menu)
    t.wait_text(m, 'Only', firmware=True)
    m.press('e')
    scr = t.wait_text(m, 'Line16', firmware=True)
    t.expect_eq(scr.find_one('Discard and Exit')[1], 3, 'help keeps its own row')
    t.check('Line17' in scr.row_text(22), 'line 17 is visible above the bottom border')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_tab_text(t):
    """Tabs in the branding and comment fit from their anchored columns."""
    menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: right_top\n'
            'interface_branding: Testing\tType\n' + menu_entry(1, 'Only', 'only', 'Testing\tComm'))
    scr = wait_menu(t, boot_menu(t, menu))
    for row, word in ((1, 'Type'), (scr.rows - 2, 'Comm')):
        t.expect_eq(scr.row_text(row).split(), ['Testing', word], f'{word} stays on its row')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_text_escapes(t):
    """Branding and comments retain cursor edits at the right anchor."""
    for brand, comment, want_brand, want_comment in (
        ('A\x1b7BC\x1b8D', 'XYZ\x1b[2DW', 'ADC', 'XWZ'),
        ('ABCD\x1b[4DHELLO', 'ABCD\x1b[4DHELLO', 'HELLO', 'HELLO'),
        ('AB\x1b[sCD\x1b[uZ', 'XYZ\b\bW', 'ABZD', 'XWZ'),
    ):
        menu = (f'timeout: no\ninterface_anchor: right_top\ninterface_branding: {brand}\n'
                + menu_entry(1, 'Only', 'only', comment))
        m = boot_menu(t, menu)
        scr = wait_menu(t, m)
        for row, word in ((1, want_brand), (scr.rows - 2, want_comment)):
            t.expect_eq(scr.row_text(row).lstrip(), word, f'{word} ends at the last column')
        m.stop()


@check(ports=UEFI_PORTS, tags=['menu'])
def menu_placement_firmware_edits(t):
    """The firmware console ignores DEC save and restore but supports CSI s and u."""
    for text, shown in (('A\x1b7BC\x1b8\x1b[2CDE', 'ABC  DE'),
                        ('A\x1b[sBC\x1b[u\x1b[2CDE', 'ABCDE')):
        menu = ('timeout: no\ngraphics: no\ninterface_anchor: right_top\n'
                f'interface_branding: {text}\n' + menu_entry(1, 'Only', 'only', text))
        m = boot_menu(t, menu)
        scr = t.wait_text(m, 'Only', firmware=True)
        for row in (1, 22):
            t.expect_eq(scr.row_text(row)[:80].lstrip(), shown, 'the edit ends in column 79')
        m.stop()


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_osc(t):
    """Both OSC terminators end the title before the rest of the name."""
    for end in ('\a', '\x1b\\'):
        click_below_label(t, 'Alpha\x1b]0;Title' + end + 'Beta', expected='AlphaBeta')
    click_below_label(t, 'Alpha\x1b]0;Title', expected='Alpha')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_wide_prefix(t):
    """With four cells left, show the first wide glyph rather than just dots."""
    menu = ('timeout: no\ninterface_resolution: 640x480\nterm_font_spacing: 8\n'
            + ''.join(menu_entry(i, '+D') for i in range(1, 16))
            + menu_entry(16, '界Alpha', 'alpha') + menu_entry(16, '界Beta', 'beta'))
    scr = t.wait_text(boot_menu(t, menu), 'ARROWS', font=Font(spacing=8))
    row = scr.find('[-]')[-1][1]
    for i, prefix in ((1, 'Al'), (2, 'Be')):
        t.check(scr.row_text(row + i).rstrip().endswith('■ ' + prefix), 'the wide prefix fits')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_tab_center(t):
    """The closest center can lie just across a tab stop."""
    menu = ('timeout: no\ninterface_resolution: 640x480\n' + menu_entry(1, 'AAAAAAA\tZZZZZZZ', 'tab'))
    scr = wait_menu(t, boot_menu(t, menu))
    t.expect_eq(scr.find_one('AAAAAAA')[0], 25, '25 cells to the left')
    t.expect_eq(scr.find_one('ZZZZZZZ')[0], 40, '24 cells to the right')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_line_controls(t):
    """A label cannot move the cursor off its row or disturb the next click."""
    for control in ('\v', '\f', '\x1b[1B', '\x1bM', '\x1b[31m'):
        click_below_label(t, 'Alpha' + control + 'Beta', expected='AlphaBeta')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_invalid_utf8(t):
    """Invalid bytes take one replacement cell without swallowing the next label."""
    mouse = default_mouse(t)
    menu = ('timeout: no\ninterface_resolution: 640x480\n'
            + menu_entry(1, 'First', 'first') + menu_entry(1, 'BadBytes', 'bad')
            + menu_entry(1, 'Short', 'short') + menu_entry(1, 'Other', 'other'))
    data = menu.encode().replace(b'BadBytes', b'A' * 63 + b'\x80\x80\x80\x80')
    m = boot_menu(t, data, mouse=mouse)
    scr = wait_menu(t, m)
    y = scr.find_one(' First ')[1]
    t.expect_eq(scr.find_one(' Short ')[1], y + 2, 'invalid bytes stay on one row')
    t.check('...' in scr.row_text(y + 1), 'the excess is clipped')
    click_entry(t, m, scr, mouse, 'Short')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_byte_boundary(t):
    """A combining mark crossing the print buffer boundary cannot wrap a full row."""
    for name in ('A' * 66 + '\u0301' * 2014, 'A' * 65 + 'É' + '\u0301' * 2014,
                 'A' * 66 + '\u0301' * 2015,
                 'A' * 65 + '\u0301' * 4096 + 'Z'):
        click_below_label(t, name, 'interface_resolution: 640x480\n', expected=name.replace('\u0301', ''))


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_cursor_tabs(t):
    """A tab moves over existing text after the cursor has moved back."""
    for move in ('\x1b[2D', '\b\b'):
        text = 'AB' + move + '\tZ'
        menu = (f'timeout: no\ninterface_resolution: 640x480\ninterface_branding: {text}\n'
                + menu_entry(1, 'Only', 'only', text))
        m = boot_menu(t, menu)
        scr = wait_menu(t, m)
        for row in (1, scr.rows - 2):
            t.expect_eq(scr.row_text(row).strip(), 'AB    Z', 'the tab preserves both letters')
        m.stop()


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_cursor_forward(t):
    """Cursor motion counts towards the right edge of the branding and comment."""
    for move in ('\x1b[2C', '\x1b[2a', '\x1b[s\x1b[5C\x1b[u\x1b[2C'):
        menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: right_top\n'
                f'interface_branding: Testing{move}Type\n'
                + menu_entry(1, 'Only', 'only', f'Testing{move}Comm'))
        m = boot_menu(t, menu)
        scr = wait_menu(t, m)
        for row, word in ((1, 'Type'), (scr.rows - 2, 'Comm')):
            t.check(scr.row_text(row).endswith('Testing  ' + word), f'{word} reaches the right edge')
        m.stop()


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_tab_offset(t):
    """Moving within a tab stop costs no cells. Crossing it would clip the name."""
    for length, offset in ((56, 1), (57, 0), (57, 1), (57, 2), (57, 3), (62, 2)):
        menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: left_top\n'
                f'interface_offset_x: {offset}\n' + menu_entry(1, 'A\t' + 'Z' * length, 'tab')
                + menu_entry(1, 'Short', 'short'))
        m = boot_menu(t, menu)
        scr = wait_menu(t, m)
        t.expect_eq(scr.find_one('Short')[0], 4 + min(offset, 2), f'offset {offset} with {length} letters')
        t.expect_eq(scr.find_one('Z' * length)[0], 8, 'the tab still ends at column eight')
        m.stop()


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_align(t):
    """interface_align lines the entries up against each other: left, center,
    or right, and right mirrors the tree decorations so they branch outwards."""
    def run(value=None):
        extra = 'interface_anchor: left_top\n'
        if value is not None:
            extra += f'interface_align: {value}\n'
        return require_block(t, boot_menu(t, placement_menu(extra)), str(value))

    scr, left = run()
    starts = [s[0] for s in entry_spans(scr)]
    t.expect_eq(len(set(starts)), 1, '[intent] left (the default) starts every line at the same column')

    scr, center = run('center')
    mids = [(s[0] + s[1]) // 2 for s in entry_spans(scr)]
    t.check(max(mids) - min(mids) <= 1, f'center puts every line at the same middle ({mids})')

    scr, right = run('right')
    ends = [s[1] for s in entry_spans(scr)]
    t.check(max(ends) - min(ends) <= 1, f'right ends every line at the same column ({ends})')

    text = screen_text(scr)
    t.check('├' not in text and '└' not in text, '[intent] right aligned lines do not branch to the left')
    t.check('┤' in text or '┘' in text or '<--' in text, '[intent] right aligned lines keep the branch on the right')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_long_label(t):
    """A long label is cut to the row, so that every entry keeps the one row the
    mouse hit test counts on: a click still boots the entry under it."""
    for align in ('center', 'right'):
        click_below_label(t, LONG_LABEL, f'interface_anchor: left_top\ninterface_align: {align}\n')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_utf8_align(t):
    """Names are measured in cells, so a name with multi-byte characters ends
    where an ASCII one of the same cell count ends."""
    menu = ('timeout: no\ninterface_anchor: left_top\ninterface_align: right\n'
            + menu_entry(1, 'Été', 'ete')
            + menu_entry(1, 'ABC', 'abc'))
    scr = wait_menu(t, boot_menu(t, menu))
    ete = scr.find_one(' Été ')
    abc = scr.find_one(' ABC ')
    t.expect_eq(ete[0] + len(' Été '), abc[0] + len(' ABC '), '[intent] Été ends where ABC ends')
    t.expect_eq(abc[1] - ete[1], 1, 'the two entries take one row each')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_align_right_top(t):
    """[intent] Under a right_top anchor, right alignment pads a short line out to
    the widest one, so that every row ends in the same column and none is left
    short by the decorations it happens to carry."""
    menu = ('timeout: no\ninterface_anchor: right_top\ninterface_align: right\n'
            + menu_entry(1, 'ABCDEFGHI', 'long')
            + menu_entry(1, 'Short', 'short'))
    scr = wait_menu(t, boot_menu(t, menu))
    ends = [s[1] for s in entry_spans(scr, ('ABCDEFGHI', 'Short'))]
    t.expect_eq(ends[0], ends[1], 'right_top: the short and the long row end in the same column')
    t.check(ends[0] >= scr.cols - 12, f'right_top: the rows end at the right edge ({ends[0]} of {scr.cols})')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_combining_align(t):
    """[intent] A combining accent takes no cells, so it does not change the
    right edge of the row containing it."""
    menu = ('timeout: no\ninterface_anchor: right_top\ninterface_align: right\n'
            + menu_entry(1, 'Cafe\u0301', 'cafe')
            + menu_entry(1, 'Test', 'test'))
    scr = wait_menu(t, boot_menu(t, menu))
    cafe = scr.find_one(' Cafe ')
    test = scr.find_one(' Test ')
    t.expect_eq(cafe[0], test[0], 'the four-cell names end in the same column')
    t.expect_eq(test[1] - cafe[1], 1, 'the names occupy consecutive rows')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_wide_ellipsis(t):
    """[intent] A wide glyph that cannot fit before an ellipsis leaves padding,
    so that the ellipsis ends where a clipped ASCII label's does."""
    menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_align: right\n'
            + menu_entry(1, WIDE_LABEL, 'wide')
            + menu_entry(1, 'A' * 80, 'ascii'))
    scr = wait_menu(t, boot_menu(t, menu))
    ends = scr.find('...')
    t.require(len(ends) == 2, 'both labels end in an ellipsis')
    t.expect_eq(ends[0][0], ends[1][0], 'both ellipses end in the same column')
    t.expect_eq(ends[1][1] - ends[0][1], 1, 'the clipped rows stay consecutive')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_tab_align(t):
    """Right alignment moves an expanded tab with the rest of the label."""
    menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: right_top\n'
            'interface_align: right\n' + menu_entry(1, 'A\tZ', 'tab')
            + menu_entry(1, 'ABCDEFGHIJ', 'ascii'))
    scr = wait_menu(t, boot_menu(t, menu))
    x, y = scr.find_one('ABCDEFGHIJ')
    t.expect_eq(scr.row_text(y - 1).find('Z'), x + 9, 'both labels end in the same column')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_repeated_tabs(t):
    """Two tab stops stay aligned with the ASCII reference across all residues."""
    menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: right_top\n'
            'interface_align: right\n' + menu_entry(1, 'ABCDEFGHIJKLMNOPQRST', 'reference'))
    for n in range(1, 9):
        menu += menu_entry(1, 'A' * n + '\tB\tZ', f'tab{n}')
    scr = wait_menu(t, boot_menu(t, menu))
    x, y = scr.find_one('ABCDEFGHIJKLMNOPQRST')
    for n in range(1, 9):
        t.expect_eq(scr.row_text(y + n).find('Z'), x + 19, f'{n} letters before the first tab')


@check(ports=ALL_PORTS, tags=['menu'])
def menu_placement_tab_block(t):
    """A tabbed row can set the width of the whole right-aligned block."""
    for offset in (0, 1, 3):
        menu = ('timeout: no\ninterface_resolution: 640x480\ninterface_anchor: left_top\n'
                f'interface_align: right\ninterface_offset_x: {offset}\n'
                + menu_entry(1, 'A\t' + 'Z' * 56, 'tab') + menu_entry(1, 'Short', 'short'))
        m = boot_menu(t, menu)
        scr = wait_menu(t, m)
        x, y = scr.find_one('Z' * 56)
        t.expect_eq((x, scr.find_one('Short')), (8, (59, y + 1)), 'both rows end at column 63')
        m.stop()
