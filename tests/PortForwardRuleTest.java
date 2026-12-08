package org.windowsios.android;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

public final class PortForwardRuleTest {
    private static void rejects(Runnable work) {
        try { work.run(); throw new AssertionError("invalid rule accepted"); }
        catch (IllegalArgumentException expected) {}
    }
    public static void main(String[] args) {
        List<PortForwardRule> rules = new ArrayList<>();
        rules.add(new PortForwardRule(false, 13389, 3389, false));
        rules.add(new PortForwardRule(true, 13389, 3389, true));
        String saved = PortForwardRule.encode(rules);
        assert saved.equals("0,13389,3389,0\n1,13389,3389,1\n");
        assert Arrays.equals(PortForwardRule.pack(rules), PortForwardRule.pack(PortForwardRule.decode(saved)));
        assert PortForwardRule.decode("").isEmpty();
        /* The value an earlier build left on a device: a newline and four spaces after the
           last rule. It must load, not report the configuration as invalid. */
        assert PortForwardRule.decode("0,13389,3389,1\n    ").size() == 1;
        assert PortForwardRule.decode("\n0,13389,3389,1\n\n").size() == 1;
        assert PortForwardRule.decode(" 0,13389,3389,1 ").size() == 1;
        assert PortForwardRule.decode("0,13389,3389,0\r\n1,13390,3389,1\r\n").size() == 2;
        assert PortForwardRule.port(" 65535 ") == 65535;
        for (String value : new String[]{"", "0", "-1", "+80", "65536", "1.5", "999999999999", "abc"})
            rejects(() -> PortForwardRule.port(value));
        rejects(() -> PortForwardRule.decode("2,80,80,0"));
        rejects(() -> PortForwardRule.decode("0,80,80,2"));
        rejects(() -> PortForwardRule.decode("0,80,80"));
        rejects(() -> PortForwardRule.decode("0,80,80,0\n0,80,81,1\n"));
        List<PortForwardRule> many = new ArrayList<>();
        for (int i = 0; i < 33; i++) many.add(new PortForwardRule(false, 20000+i, 80, false));
        rejects(() -> PortForwardRule.pack(many));
        System.out.println("PASS: forwarding persistence roundtrip, protocol/scope, duplicate listeners, ranges and malformed records");
    }
}
