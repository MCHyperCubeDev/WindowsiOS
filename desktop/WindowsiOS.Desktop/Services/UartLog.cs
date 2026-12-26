using System.Text;

namespace WindowsiOS_Desktop.Services;

// The serial console also carries UEFI cursor/color commands, split across reads.
internal sealed class UartLog
{
    private int _escape;
    private bool _space;

    internal string Decode(ReadOnlySpan<char> input)
    {
        var text = new StringBuilder(input.Length);
        foreach (char value in input)
        {
            if (_escape == 1) { _escape = value == '[' ? 2 : value == ']' ? 3 : 0; continue; }
            if (_escape == 2)
            {
                if (value is >= '@' and <= '~')
                {
                    _escape = 0;
                    if (value is 'H' or 'f') { text.Append('\n'); _space = false; }
                }
                continue;
            }
            if (_escape == 3) { if (value == '\a') _escape = 0; else if (value == '\x1b') _escape = 4; continue; }
            if (_escape == 4) { _escape = value == '\\' ? 0 : 3; continue; }
            if (value == '\x1b') { _escape = 1; continue; }
            if (char.IsControl(value) && value is not ('\n' or '\r' or '\t')) continue;
            if (value is ' ' or '\t')
            {
                if (!_space) text.Append(' ');
                _space = true;
            }
            else { text.Append(value); _space = false; }
        }
        return text.ToString();
    }
}
