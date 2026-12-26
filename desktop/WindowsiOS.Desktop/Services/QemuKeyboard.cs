namespace WindowsiOS_Desktop.Services;

internal static class QemuKeyboard
{
    internal static string? Qcode(uint usage)
    {
        if (usage is >= 4 and <= 29) return ((char)('a' + usage - 4)).ToString();
        if (usage is >= 0x1e and <= 0x26) return (usage - 0x1d).ToString(System.Globalization.CultureInfo.InvariantCulture);
        if (usage is >= 0x3a and <= 0x45) return "f" + (usage - 0x39).ToString(System.Globalization.CultureInfo.InvariantCulture);
        if (usage is >= 0x59 and <= 0x61) return "kp_" + (usage - 0x58).ToString(System.Globalization.CultureInfo.InvariantCulture);
        return usage switch
        {
            0x27 => "0", 0x28 => "ret", 0x29 => "esc", 0x2a => "backspace", 0x2b => "tab", 0x2c => "spc",
            0x2d => "minus", 0x2e => "equal", 0x2f => "bracket_left", 0x30 => "bracket_right",
            0x31 => "backslash", 0x33 => "semicolon", 0x34 => "apostrophe", 0x35 => "grave_accent",
            0x36 => "comma", 0x37 => "dot", 0x38 => "slash", 0x39 => "caps_lock",
            0x46 => "print", 0x47 => "scroll_lock", 0x48 => "pause", 0x49 => "insert", 0x4a => "home",
            0x4b => "pgup", 0x4c => "delete", 0x4d => "end", 0x4e => "pgdn", 0x4f => "right",
            0x50 => "left", 0x51 => "down", 0x52 => "up", 0x53 => "num_lock", 0x54 => "kp_divide",
            0x55 => "kp_multiply", 0x56 => "kp_subtract", 0x57 => "kp_add", 0x58 => "kp_enter",
            0x62 => "kp_0", 0x63 => "kp_decimal", 0x65 => "menu",
            0xe0 => "ctrl", 0xe1 => "shift", 0xe2 => "alt", 0xe3 => "meta_l",
            0xe4 => "ctrl_r", 0xe5 => "shift_r", 0xe6 => "alt_r", 0xe7 => "meta_r",
            _ => null,
        };
    }
}
