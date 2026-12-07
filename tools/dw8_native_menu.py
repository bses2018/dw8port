"""Native menu entries for the port (dw8_patches.py option `graphicstab`; graphics_tab agent, 2026-11-06).

Two of the game's own menu entries are repurposed; the game's code writes a request byte into a
small cave and the GPU side (gpu/shim/ucport_native_menu.cpp) polls it every presented frame:

  1. Options screen, fourth entry.  The PS4 Options list is DISPLAY / CONTROLLER / SOUND / NETWORK
     (banner textures bf0937d4a2132d81 / 8283f52bf934435a / b42ead924bb2a0d6 / ee49331f9529b9a9;
     the sprite ids 0x18 / 0x16 / 0x48 / 0x71 at 0xf5f340).  NETWORK opens the online "Matching
     Settings" page (its one row is text 452 of string table 4), meaningless on PC.  The list is
     the container built by 0x7bfd90 (vtable 0x11668e0): cursor at +0x3c, state at +0x38, pages at
     +0x15a8 / +0x3e10 / +0xb318 / +0xf4e8 chosen by the jump table at 0x7c072c.  Its input
     handler 0x7c0480 plays the decide sound and, at 0x7c0532, sets state 1 and opens the page of
     the cursor.  The hook: cursor 3 writes request 1 (open the port's menu) and leaves the
     list as it is (state 0, result -1); tools/graphics_tab.py relabels the NETWORK banner as
     GRAPHICS.
  2. Main menu, eighth entry (index 7).  The main menu (0x90cc10 builds its 9 items: 0 Story,
     1 Free, 2 Ambition, 3 Challenge, 4 Gallery, 5 Encyclopedia, 6 Options, 7 "Use the DYNASTY
     WARRIORS 8 disc to add additional game play modes" (text 813; the Xtreme Legends add-on's
     import entry, hidden in the Complete Edition), 8 Resume) gets item 7 back: 0x90cc50 skips
     item 7 (`cmp ebx, 7`), now it never matches, so the item is enabled and counted like the
     others.  Its confirm handler (0x911be0: `cmp r14d, 7` at 0x911d67, the item's own import
     flow at 0x911d71 which afterwards hides the item, state 9) now writes request 2 (quit) and
     takes the handler's common exit at 0x9121fc instead.  tools/graphics_tab.py relabels text
     813 and the entry's banner as QUIT GAME.

Cave: 0x1121e00 (zero padding at the end of the text segment, below FPS_AREA at 0x1122000;
nothing refers to it).  Every site's original bytes are checked first.
"""
import struct

MENU_DATA = 0x1121E00        # +0 u8 request: 1 = open the port's settings menu, 2 = quit the game
MENU_SOUND = MENU_DATA + 1   # +1 u8 sound for the port's GRAPHICS page: 1 cursor, 2 decide, 3 cancel
MENU_DATA_SIZE = 16
MENU_CODE = 0x1121E20
MENU_END = 0x1121F00

# (description, site, original bytes)
OPTIONS_CONFIRM = ("options confirm (0x7c0532)", 0x7C0532, bytes.fromhex('c7433801000000' '8b433c'))
OPTIONS_RESUME = 0x7C0539    # after our copy of `mov dword [rbx+0x38], 1`: `mov eax, [rbx+0x3c]` again
OPTIONS_EXIT = 0x7C064A      # the handler's exit: returns [rbp-0x2c] (-1: nothing chosen)
# The main menu's Options screen is another container (built by 0x87b000, vtable 0x116cb10;
# the one above is the pause / camp menus' Options): state at +0xb68, cursor at +0xb6c over 7
# entries (sprite ids at 0xdee9b0: 0x18 DISPLAY, 0x16 CONTROLLER, 0x48 SOUND, 0x71 NETWORK,
# 0x25, 0x40, 0x49), chosen index at +0xb70, the page at +0xb78 (jump table 0x87ba04: 3 ->
# +0x114a8, the Matching Settings page, which then opens as a sub-screen: "Any / Same platform").
# Its input handler 0x87b7d0 plays the decide sound, sets state 1 (0x87b822) and at 0x87b83a
# copies the cursor to +0xb70 before the jump table.  The hook: cursor 3 writes request 1, puts
# the state back to 0 and leaves through the handler's exit (0x87b9ef: xor eax, eax; ret).
OPTIONS2_CONFIRM = ("main menu options confirm (0x87b83a)", 0x87B83A, bytes.fromhex('8b836c0b0000' '8983700b0000'))
OPTIONS2_RESUME = 0x87B846    # `cmp rax, 6` and the jump table
OPTIONS2_EXIT = 0x87B9EF      # xor eax, eax; epilogue
MAIN_CONFIRM = ("main menu confirm (0x911d67)", 0x911D67, bytes.fromhex('4183fe07' '0f85d6010000'))
MAIN_NOT_7 = 0x911F47        # the original jne target
MAIN_EXIT = 0x9121FC         # the handler's common exit (the cancel path uses it too)
# The GRAPHICS page plays the game's own menu sounds: 0xa1b2e0 (the pad getter every menu's input
# calls, on the game's thread, whichever page is open) plays what the page asked for (MENU_SOUND).
SOUND_CURSOR, SOUND_DECIDE, SOUND_CANCEL = 0x9A1480, 0x9A1300, 0x9A1380
PAD_GETTER = ("pad getter (0xa1b2e0)", 0xA1B2E0, bytes.fromhex('488d053943a700' '488b00' 'c3'))
PAD_OBJECT = 0x148F620       # its global: lea rax, [rip+...] at 0xa1b2e0
MAIN_UNHIDE = ("main menu item 7 (0x90cc50)", 0x90CC50, bytes.fromhex('83fb07'), bytes.fromhex('83fb09'))


def _rel(at, size, target):
    return struct.pack('<i', target - (at + size))


def patches(image, WRITABLE):
    """The patch entries; WRITABLE is dw8_patches.WRITABLE (the cave data must be written by the
    game and read by the GPU side)."""
    if any(image[MENU_DATA:MENU_END]):
        raise SystemExit(f'native menu cave at {MENU_DATA:#x} is not empty')
    for desc, site, original, *_ in (OPTIONS_CONFIRM, MAIN_CONFIRM, MAIN_UNHIDE, PAD_GETTER):
        if image[site:site + len(original)] != original:
            raise SystemExit(f'{desc}: unexpected code {image[site:site + len(original)].hex(" ")}')
    out = [("native menu data", MENU_DATA, bytes(MENU_DATA_SIZE)),
           ("native menu data writable", MENU_DATA, WRITABLE(MENU_DATA_SIZE))]

    # Cave 1: the Options list's confirm.
    c = MENU_CODE
    code = bytearray()
    code += b'\x8b\x43\x3c'                                   # mov eax, [rbx+0x3c]  (cursor)
    code += b'\x83\xf8\x03'                                   # cmp eax, 3
    code += b'\x75\x07'                                       # jne normal (+7)
    at = c + len(code)
    code += b'\xc6\x05' + _rel(at, 7, MENU_DATA) + b'\x01'    # mov byte [MENU_DATA], 1
    # normal (the game's own page opens: the port draws its rows on that page's panel):
    code += b'\xc7\x43\x38\x01\x00\x00\x00'                   # mov dword [rbx+0x38], 1 (displaced)
    at = c + len(code)
    code += b'\xe9' + _rel(at, 5, OPTIONS_RESUME)             # jmp back (the page opens)
    out.append(("native menu options cave", c, bytes(code)))
    desc, site, original = OPTIONS_CONFIRM
    jump = b'\xe9' + _rel(site, 5, c)
    out.append((desc, site, jump + b'\x90' * (len(original) - 5)))

    # Cave 2: the main menu's confirm on item 7.
    c2 = c + ((len(code) + 15) & ~15)
    code = bytearray()
    code += b'\x41\x83\xfe\x07'                               # cmp r14d, 7 (displaced)
    at = c2 + len(code)
    code += b'\x0f\x85' + _rel(at, 6, MAIN_NOT_7)             # jne (the original target)
    at = c2 + len(code)
    code += b'\xc6\x05' + _rel(at, 7, MENU_DATA) + b'\x02'    # mov byte [MENU_DATA], 2
    at = c2 + len(code)
    code += b'\xe9' + _rel(at, 5, MAIN_EXIT)                  # jmp the handler's exit
    assert c2 + len(code) <= MENU_END
    out.append(("native menu quit cave", c2, bytes(code)))
    desc, site, original = MAIN_CONFIRM
    jump = b'\xe9' + _rel(site, 5, c2)
    out.append((desc, site, jump + b'\x90' * (len(original) - 5)))

    # Cave 3: the main menu's Options list (container 2), confirm on NETWORK (cursor 3).
    c3 = c2 + ((len(code) + 15) & ~15)
    code = bytearray()
    code += b'\x8b\x83\x6c\x0b\x00\x00'                       # mov eax, [rbx+0xb6c]  (cursor; displaced)
    code += b'\x83\xf8\x03'                                   # cmp eax, 3
    code += b'\x75\x07'                                       # jne normal (+7)
    at = c3 + len(code)
    code += b'\xc6\x05' + _rel(at, 7, MENU_DATA) + b'\x01'    # mov byte [MENU_DATA], 1
    # normal (the page opens, as in the other list):
    code += b'\x89\x83\x70\x0b\x00\x00'                       # mov [rbx+0xb70], eax (displaced)
    at = c3 + len(code)
    code += b'\xe9' + _rel(at, 5, OPTIONS2_RESUME)            # jmp back (cmp rax, 6; the page opens)
    assert c3 + len(code) <= MENU_END
    out.append(("native menu options (main menu) cave", c3, bytes(code)))
    desc, site, original = OPTIONS2_CONFIRM
    jump = b'\xe9' + _rel(site, 5, c3)
    out.append((desc, site, jump + b'\x90' * (len(original) - 5)))

    # Cave 4: the menu sounds. A subroutine (entered with rsp 16-aligned, after a call from the
    # getter's first instruction) that keeps the argument registers; then the getter itself.
    c4 = c3 + ((len(code) + 15) & ~15)
    code = bytearray()
    at = c4 + len(code)
    code += b'\x0f\xb6\x05' + _rel(at, 7, MENU_SOUND)         # movzx eax, byte [MENU_SOUND]
    code += b'\x85\xc0'                                       # test eax, eax
    skip = len(code)
    code += b'\x74\x00'                                       # je ret (patched below)
    at = c4 + len(code)
    code += b'\xc6\x05' + _rel(at, 7, MENU_SOUND) + b'\x00'    # mov byte [MENU_SOUND], 0
    code += b'\x57\x56\x52\x51'                               # push rdi; rsi; rdx; rcx
    code += b'\x83\xf8\x01\x74\x0c'                           # cmp eax, 1; je cursor (+12)
    code += b'\x83\xf8\x02\x74\x0e'                           # cmp eax, 2; je decide (+14)
    at = c4 + len(code)
    code += b'\xe8' + _rel(at, 5, SOUND_CANCEL) + b'\xeb\x0c'   # call cancel; jmp done (+12)
    at = c4 + len(code)
    code += b'\xe8' + _rel(at, 5, SOUND_CURSOR) + b'\xeb\x05'   # cursor: call; jmp done (+5)
    at = c4 + len(code)
    code += b'\xe8' + _rel(at, 5, SOUND_DECIDE)                # decide: call
    code += b'\x59\x5a\x5e\x5f'                               # done: pop rcx; rdx; rsi; rdi
    code[skip + 1] = len(code) - (skip + 2)                   # je -> ret
    code += b'\xc3'                                           # ret
    tail = len(code)
    at = c4 + tail
    code += b'\xe8' + _rel(at, 5, c4)                      # call the subroutine
    at = c4 + len(code)
    code += b'\x48\x8d\x05' + _rel(at, 7, PAD_OBJECT)      # lea rax, [PAD_OBJECT] (displaced)
    code += b'\x48\x8b\x00\xc3'                            # mov rax, [rax]; ret (displaced)
    desc, site, original = PAD_GETTER
    out.append((desc, site, b'\xe9' + _rel(site, 5, c4 + tail) + b'\x90' * (len(original) - 5)))
    assert c4 + len(code) <= MENU_END, hex(c4 + len(code))
    out.append(("native menu sound cave", c4, bytes(code)))

    # Item 7 is built like the others (the hide branch never matches).
    desc, site, original, new = MAIN_UNHIDE
    out.append((desc, site, new))
    return out
