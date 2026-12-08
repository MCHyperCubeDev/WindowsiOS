package org.windowsios.android;

import java.util.ArrayList;
import java.util.List;

final class PortForwardRule {
    static final int MAX = 32;
    final boolean udp, lan;
    final int host, guest;

    PortForwardRule(boolean udp, int host, int guest, boolean lan) {
        if (host < 1 || host > 65535 || guest < 1 || guest > 65535)
            throw new IllegalArgumentException("端口必须是 1–65535 的整数。");
        this.udp = udp; this.host = host; this.guest = guest; this.lan = lan;
    }

    static int port(String text) {
        if (!text.trim().matches("[0-9]+")) throw new IllegalArgumentException("端口必须是 1–65535 的整数。");
        try {
            int value = Integer.parseInt(text.trim());
            if (value < 1 || value > 65535) throw new NumberFormatException();
            return value;
        } catch (NumberFormatException error) { throw new IllegalArgumentException("端口必须是 1–65535 的整数。"); }
    }

    static int[] pack(List<PortForwardRule> rules) {
        if (rules.size() > MAX) throw new IllegalArgumentException("最多支持 32 条端口映射。");
        int[] data = new int[rules.size() * 4];
        for (int i = 0; i < rules.size(); i++) {
            PortForwardRule r = rules.get(i);
            for (int j = 0; j < i; j++) if (rules.get(j).udp == r.udp && rules.get(j).host == r.host)
                throw new IllegalArgumentException("同一协议的手机端口不能重复。");
            data[i*4] = r.udp ? 1 : 0; data[i*4+1] = r.host; data[i*4+2] = r.guest; data[i*4+3] = r.lan ? 1 : 0;
        }
        return data;
    }

    static String encode(List<PortForwardRule> rules) {
        int[] data = pack(rules);
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < data.length; i++) text.append(data[i]).append(i % 4 == 3 ? '\n' : ',');
        return text.toString();
    }

    static List<PortForwardRule> decode(String text) {
        List<PortForwardRule> rules = new ArrayList<>();
        if (text == null || text.isEmpty()) return rules;
        for (String line : text.split("\n")) {
            /* An empty or indented line carries no rule: the value written by an earlier
               build ends with a newline and spaces, and split() keeps that as a line. */
            line = line.trim();
            if (line.isEmpty()) continue;
            String[] parts = line.split(",", -1);
            for (int i = 0; i < parts.length; i++) parts[i] = parts[i].trim();
            if (parts.length != 4 || !parts[0].matches("[01]") || !parts[3].matches("[01]"))
                throw new IllegalArgumentException("保存的端口映射配置无效。");
            rules.add(new PortForwardRule(parts[0].equals("1"), port(parts[1]), port(parts[2]), parts[3].equals("1")));
        }
        pack(rules);
        return rules;
    }
}
