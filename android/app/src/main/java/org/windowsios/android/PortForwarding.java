package org.windowsios.android;

import android.app.Activity;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.util.Log;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import androidx.appcompat.app.AlertDialog;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;
import java.util.ArrayList;
import java.util.List;

final class PortForwarding {
    private static final String PREFS = "port-forwarding", KEY = "rules";

    static void restore(Context context) {
        try {
            String error = VmNative.portForwards(PortForwardRule.pack(load(context)));
            if (error != null && !error.isEmpty()) Log.w("WindowsARM64", error);
        } catch (IllegalArgumentException error) { Log.w("WindowsARM64", "Cannot restore port forwards", error); }
    }

    private static List<PortForwardRule> load(Context context) {
        return PortForwardRule.decode(context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY, ""));
    }

    static void show(Activity activity) {
        final List<PortForwardRule> rules;
        try { rules = load(activity); }
        catch (IllegalArgumentException error) {
            new MaterialAlertDialogBuilder(activity).setMessage(error.getMessage()).setPositiveButton(R.string.close, null).show();
            return;
        }
        int pad = (int)(20 * activity.getResources().getDisplayMetrics().density);
        LinearLayout content = column(activity, pad);
        TextView help = new TextView(activity);
        help.setText("将手机端口转发到 Windows 10.0.2.15。默认仅本机访问；允许局域网后，其他设备使用手机 IP 连接。\n例如远程桌面：手机端口 13389 → 虚拟机端口 3389。Windows 内仍需开启对应服务。配置自动保存，下次启动恢复。");
        content.addView(help);
        LinearLayout rows = column(activity, 0);
        content.addView(rows);
        ScrollView scroll = new ScrollView(activity); scroll.addView(content);
        AlertDialog dialog = new MaterialAlertDialogBuilder(activity).setTitle(R.string.port_forwarding)
            .setView(scroll).setNegativeButton(R.string.close, null).setPositiveButton("添加映射", null).create();
        List<TextView> statuses = new ArrayList<>();
        Runnable[] render = new Runnable[1];
        render[0] = () -> {
            rows.removeAllViews(); statuses.clear();
            if (rules.isEmpty()) {
                TextView empty = new TextView(activity); empty.setText("\n尚未添加映射。"); rows.addView(empty);
            }
            for (int i = 0; i < rules.size(); i++) {
                final int index = i;
                PortForwardRule r = rules.get(i);
                TextView label = new TextView(activity); label.setTextIsSelectable(true); label.setPadding(0, pad, 0, 0);
                label.setText((r.udp ? "UDP " : "TCP ") + (r.lan ? "手机IP" : "127.0.0.1") + ":" + r.host + " → 10.0.2.15:" + r.guest);
                rows.addView(label);
                TextView status = new TextView(activity); statuses.add(status); rows.addView(status);
                LinearLayout actions = new LinearLayout(activity); rows.addView(actions);
                button(actions, "修改", () -> edit(activity, rules, index, render[0]));
                button(actions, "删除", () -> {
                    List<PortForwardRule> next = new ArrayList<>(rules); next.remove(index);
                    if (save(activity, next)) { rules.clear(); rules.addAll(next); render[0].run(); }
                });
            }
        };
        Handler handler = new Handler(Looper.getMainLooper());
        Runnable poll = new Runnable() {
            @Override public void run() {
                int[] states = VmNative.portForwardStates();
                for (int i = 0; i < statuses.size(); i++) {
                    int state = i < states.length ? states[i] : -1;
                    statuses.get(i).setText(state == 0 ? "监听中（不代表 Windows 服务已开启）" :
                        state == -2 ? "已保存，等待虚拟网络启动" : state == -1 ? "正在应用…" :
                        "已保存，但监听失败：端口可能被占用或无权限（errno " + state + "）。修改或重新保存可重试。");
                }
                handler.postDelayed(this, 1000);
            }
        };
        dialog.setOnDismissListener(ignored -> handler.removeCallbacks(poll));
        dialog.setOnShowListener(ignored -> dialog.getButton(AlertDialog.BUTTON_POSITIVE)
            .setOnClickListener(view -> edit(activity, rules, -1, render[0])));
        render[0].run(); dialog.show(); handler.post(poll);
    }

    private static boolean save(Activity activity, List<PortForwardRule> rules) {
        try {
            String encoded = PortForwardRule.encode(rules);
            String error = VmNative.portForwards(PortForwardRule.pack(rules));
            if (error != null && !error.isEmpty()) throw new IllegalArgumentException(error);
            activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString(KEY, encoded).apply();
            return true;
        } catch (IllegalArgumentException error) {
            new MaterialAlertDialogBuilder(activity).setMessage(error.getMessage()).setPositiveButton(R.string.close, null).show();
            return false;
        }
    }

    private static void edit(Activity activity, List<PortForwardRule> rules, int index, Runnable changed) {
        PortForwardRule previous = index < 0 ? new PortForwardRule(false, 13389, 3389, false) : rules.get(index);
        LinearLayout content = column(activity, (int)(20 * activity.getResources().getDisplayMetrics().density));
        RadioGroup protocol = new RadioGroup(activity); protocol.setOrientation(LinearLayout.HORIZONTAL);
        RadioButton tcp = new RadioButton(activity); tcp.setText("TCP"); tcp.setId(android.view.View.generateViewId()); protocol.addView(tcp);
        RadioButton udp = new RadioButton(activity); udp.setText("UDP"); udp.setId(android.view.View.generateViewId()); protocol.addView(udp);
        protocol.check(previous.udp ? udp.getId() : tcp.getId()); content.addView(protocol);
        TextInputEditText host = portField(activity, content, "手机监听端口", previous.host);
        TextInputEditText guest = portField(activity, content, "Windows 虚拟机端口", previous.guest);
        MaterialCheckBox lan = new MaterialCheckBox(activity); lan.setText("允许局域网连接"); lan.setChecked(previous.lan); content.addView(lan);
        TextView error = new TextView(activity); error.setAccessibilityLiveRegion(android.view.View.ACCESSIBILITY_LIVE_REGION_POLITE); content.addView(error);
        AlertDialog dialog = new MaterialAlertDialogBuilder(activity).setTitle(index < 0 ? "添加端口映射" : "修改端口映射")
            .setView(content).setNegativeButton(R.string.cancel, null).setPositiveButton("保存并应用", null).create();
        dialog.setOnShowListener(ignored -> dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
            try {
                PortForwardRule rule = new PortForwardRule(protocol.getCheckedRadioButtonId() == udp.getId(),
                    PortForwardRule.port(host.getText().toString()), PortForwardRule.port(guest.getText().toString()), lan.isChecked());
                List<PortForwardRule> next = new ArrayList<>(rules);
                if (index < 0) next.add(rule); else next.set(index, rule);
                PortForwardRule.pack(next);
                if (save(activity, next)) { rules.clear(); rules.addAll(next); changed.run(); dialog.dismiss(); }
            } catch (IllegalArgumentException exception) { error.setText(exception.getMessage()); }
        }));
        dialog.show();
    }

    private static TextInputEditText portField(Activity activity, LinearLayout content, String label, int value) {
        TextInputLayout field = new TextInputLayout(activity); field.setHint(label); field.setBoxBackgroundMode(TextInputLayout.BOX_BACKGROUND_OUTLINE);
        TextInputEditText input = new TextInputEditText(field.getContext()); input.setSingleLine(true); input.setInputType(InputType.TYPE_CLASS_NUMBER);
        input.setText(Integer.toString(value)); field.addView(input); content.addView(field); return input;
    }

    private static LinearLayout column(Context context, int pad) {
        LinearLayout layout = new LinearLayout(context); layout.setOrientation(LinearLayout.VERTICAL); layout.setPadding(pad, pad / 2, pad, pad / 2); return layout;
    }

    private static void button(LinearLayout parent, String text, Runnable action) {
        MaterialButton button = new MaterialButton(parent.getContext(), null, com.google.android.material.R.attr.materialButtonOutlinedStyle);
        button.setText(text); button.setOnClickListener(view -> action.run()); parent.addView(button);
    }
}
