/* Pure policy shared by the Windows hook and native checks. VK numbers are
 * stable Win32 virtual-key codes; no focus/input side effects live here. */
#pragma once
enum {
    WSK_WINDOWS = 1 << 0, WSK_ALT_TAB = 1 << 1, WSK_ALT_ESC = 1 << 2,
    WSK_ALT_F4 = 1 << 3, WSK_ALT_ENTER = 1 << 4, WSK_ALT_SPACE = 1 << 5,
    WSK_CTRL_ESC = 1 << 6, WSK_CTRL_SHIFT_ESC = 1 << 7,
    WSK_PRINTSCREEN = 1 << 8,
};
static inline int Win_SystemKeyBlocked(unsigned mask, unsigned vk,
                                       int alt, int ctrl, int shift, int win)
{
    if ((mask & WSK_WINDOWS) && (vk == 0x5b || vk == 0x5c || win)) return 1;
    if (alt) {
        if (vk == 0x09 && (mask & WSK_ALT_TAB)) return 1;
        if (vk == 0x1b && (mask & WSK_ALT_ESC)) return 1;
        if (vk == 0x73 && (mask & WSK_ALT_F4)) return 1;
        if (vk == 0x0d && (mask & WSK_ALT_ENTER)) return 1;
        if (vk == 0x20 && (mask & WSK_ALT_SPACE)) return 1;
    }
    if (ctrl && !alt && vk == 0x1b &&
        (mask & (shift ? WSK_CTRL_SHIFT_ESC : WSK_CTRL_ESC))) return 1;
    return vk == 0x2c && (mask & WSK_PRINTSCREEN);
}
