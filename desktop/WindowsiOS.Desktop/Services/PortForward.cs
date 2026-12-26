using System.Globalization;

namespace WindowsiOS_Desktop.Services;

internal sealed record PortForward(string Protocol, int HostPort, int GuestPort, bool AllowLan)
{
    internal static IReadOnlyList<PortForward> Parse(string text)
    {
        var rules = new List<PortForward>();
        var used = new HashSet<(string, int)>();
        foreach (string line in text.Split(['\r', '\n'], StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries))
        {
            string[] fields = line.Split(':', StringSplitOptions.TrimEntries);
            if (fields.Length is < 3 or > 4 || fields[0] is not ("tcp" or "udp") ||
                !int.TryParse(fields[1], NumberStyles.None, CultureInfo.InvariantCulture, out int host) ||
                !int.TryParse(fields[2], NumberStyles.None, CultureInfo.InvariantCulture, out int guest) ||
                host is < 1 or > 65535 || guest is < 1 or > 65535 ||
                (fields.Length == 4 && fields[3] != "lan") || !used.Add((fields[0], host)) || rules.Count == 32)
                throw new FormatException("Invalid or duplicate port forwarding rule.");
            rules.Add(new(fields[0], host, guest, fields.Length == 4));
        }
        return rules;
    }

    internal string QemuArgument => string.Create(CultureInfo.InvariantCulture,
        $"hostfwd={Protocol}:{(AllowLan ? "0.0.0.0" : "127.0.0.1")}:{HostPort}-:{GuestPort}");
}
