package org.windowsios.android;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.accessibility.AccessibilityNodeInfo;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import androidx.appcompat.widget.AppCompatButton;
import java.util.ArrayList;

/** Surface keycaps, colors and ANSI width ratios from iOS LaptopDeckView. */
final class VmKeyboardView extends ScrollView {
    private final GuestKeys keys;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ArrayList<Keycap> keycaps = new ArrayList<>();
    private boolean fn;
    private boolean caps;
    private final LinearLayout deck;

    VmKeyboardView(Context context, GuestKeys keys, Runnable releaseAll) {
        super(context);
        this.keys = keys;
        setFillViewport(false);
        setBackgroundColor(Color.rgb(7, 9, 14));
        setContentDescription("虚拟机键盘");
        setLayoutDirection(View.LAYOUT_DIRECTION_LTR);
        LinearLayout column = new LinearLayout(context);
        column.setOrientation(LinearLayout.VERTICAL);
        addView(column);
        AppCompatButton release = new AppCompatButton(context);
        release.setText("释放全部按键");
        release.setTextColor(Color.rgb(222, 234, 255));
        release.setTextSize(12);
        release.setMinHeight(dp(40));
        release.setMinimumHeight(dp(40));
        release.setBackgroundColor(Color.rgb(15, 20, 32));
        release.setOnClickListener(view -> releaseAll.run());
        column.addView(release, new LinearLayout.LayoutParams(-1, dp(40)));
        HorizontalScrollView horizontal = new HorizontalScrollView(context);
        horizontal.setFillViewport(true);
        horizontal.setHorizontalScrollBarEnabled(true);
        column.addView(horizontal, new LinearLayout.LayoutParams(-1, -2));
        deck = new LinearLayout(context);
        deck.setOrientation(LinearLayout.VERTICAL);
        deck.setPadding(dp(6), dp(5), dp(6), dp(5));
        deck.setMinimumWidth(dp(720));
        horizontal.addView(deck, new HorizontalScrollView.LayoutParams(-1, -2));

        LinearLayout row = row();
        add(row, "Esc", null, 0x29, 1.08f);
        for (int i = 1; i <= 12; i++) add(row, "F" + i, null, 0x39 + i, 1);
        add(row, "Del", null, 0x4c, 1.15f);
        row = row();
        add(row, "`", "~", 0x35, 1);
        String numbers = "1234567890", shifted = "!@#$%^&*()";
        for (int i = 0; i < 10; i++) add(row, numbers.substring(i, i + 1),
            shifted.substring(i, i + 1), i == 9 ? 0x27 : 0x1e + i, 1);
        add(row, "-", "_", 0x2d, 1); add(row, "=", "+", 0x2e, 1);
        add(row, "⌫", null, 0x2a, 1.65f);
        row = row();
        add(row, "Tab", null, 0x2b, 1.48f);
        letters(row, "qwertyuiop");
        add(row, "[", "{", 0x2f, 1); add(row, "]", "}", 0x30, 1);
        add(row, "\\", "|", 0x31, 1.17f);
        row = row();
        add(row, "Caps", null, 0x39, 1.75f);
        letters(row, "asdfghjkl");
        add(row, ";", ":", 0x33, 1); add(row, "'", "\"", 0x34, 1);
        add(row, "Enter", null, 0x28, 1.90f);
        row = row();
        add(row, "Shift", null, 0xe1, 2.22f);
        letters(row, "zxcvbnm");
        add(row, ",", "<", 0x36, 1); add(row, ".", ">", 0x37, 1);
        add(row, "/", "?", 0x38, 1);
        add(row, "Shift", null, 0xe5, 2.42f);
        row = row();
        add(row, "Ctrl", null, 0xe0, 1.25f); add(row, "Fn", null, 0, 1.10f);
        add(row, "Win", null, 0xe3, 1.20f); add(row, "Alt", null, 0xe2, 1.20f);
        add(row, "Space", null, 0x2c, 5.35f); add(row, "Alt", null, 0xe6, 1.15f);
        add(row, "←", "Home", 0x50, 1.05f);
        LinearLayout arrows = new LinearLayout(context);
        arrows.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams arrowParams = new LinearLayout.LayoutParams(0, -1, 1.05f);
        arrowParams.setMargins(dp(1.6f), dp(1.6f), dp(1.6f), dp(1.6f));
        row.addView(arrows, arrowParams);
        for (int usage : new int[]{0x52, 0x51}) {
            Keycap key = new Keycap(usage == 0x52 ? "↑" : "↓", usage == 0x52 ? "PgUp" : "PgDn", usage);
            keycaps.add(key);
            arrows.addView(key, new LinearLayout.LayoutParams(-1, 0, 1));
        }
        add(row, "→", "End", 0x4f, 1.05f);
        refresh();
    }

    private int dp(float value) { return Math.round(value * getResources().getDisplayMetrics().density); }

    private LinearLayout row() {
        LinearLayout row = new LinearLayout(getContext());
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setMotionEventSplittingEnabled(true);
        deck.addView(row, new LinearLayout.LayoutParams(-1, dp(deck.getChildCount() == 0 ? 36 : 48)));
        return row;
    }

    private void letters(LinearLayout row, String letters) {
        for (char letter : letters.toCharArray())
            add(row, String.valueOf(letter), null, HidText.encode(String.valueOf(letter))[0], 1);
    }

    private void add(LinearLayout row, String label, String shifted, int usage, float weight) {
        Keycap key = new Keycap(label, shifted, usage);
        keycaps.add(key);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(0, -1, weight);
        params.setMargins(dp(1.6f), dp(1.6f), dp(1.6f), dp(1.6f));
        row.addView(key, params);
    }

    void releaseTouches() {
        handler.removeCallbacksAndMessages(null);
        for (Keycap key : keycaps) key.release();
    }

    void reset() {
        releaseTouches();
        keys.release(GuestKeys.SCREEN);
        fn = false;
        refresh();
    }

    void refresh() {
        for (Keycap key : keycaps) key.refresh();
    }

    void syncLeds(int leds) {
        boolean value = (leds & 2) != 0;
        if (caps != value) { caps = value; refresh(); }
    }

    private final class Keycap extends AppCompatButton {
        final String label, shifted;
        final int usage;
        int pressedUsage;
        boolean touching;
        final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);

        Keycap(String label, String shifted, int usage) {
            super(VmKeyboardView.this.getContext());
            this.label = label; this.shifted = shifted; this.usage = usage;
            setAllCaps(false);
            setTextSize(12);
            setTextColor(Color.rgb(240, 245, 255));
            setGravity(Gravity.CENTER);
            setPadding(0, 0, 0, 0);
            setMinWidth(0); setMinimumWidth(0); setMinHeight(0); setMinimumHeight(0);
            setSingleLine(false);
            setBackgroundTintList(null);
            setElevation(dp(0.8f));
            setContentDescription(label.equals("⌫") ? "退格" : label.equals("Win") ? "Windows 键" : label);
            setClickable(true);
        }

        boolean modifier() { return usage >= 0xe0 && usage <= 0xe7; }
        boolean active() { return modifier() ? keys.held(usage, GuestKeys.SCREEN) : usage == 0 ? fn : usage == 0x39 && caps; }
        int actualUsage() {
            if (fn) {
                if (usage == 0x50) return 0x4a;
                if (usage == 0x4f) return 0x4d;
                if (usage == 0x52) return 0x4b;
                if (usage == 0x51) return 0x4e;
            }
            return usage;
        }

        void refresh() {
            boolean shift = keys.held(0xe1, GuestKeys.SCREEN | GuestKeys.HARDWARE) ||
                keys.held(0xe5, GuestKeys.SCREEN | GuestKeys.HARDWARE);
            String text = label;
            if (label.length() == 1 && Character.isLetter(label.charAt(0)))
                text = (shift ^ caps) ? label.toUpperCase(java.util.Locale.ROOT) : label;
            else if (shifted != null) text = fn && usage >= 0x4f && usage <= 0x52 ? shifted :
                usage >= 0x4f && usage <= 0x52 ? label : shifted + "\n" + label;
            setText(label.equals("Win") || label.equals("Space") ? "" : text);
            int top = touching ? 0xff384563 : active() ? 0xff242e47 : 0xff0e111b;
            int bottom = touching ? 0xff29334d : active() ? 0xff1a2136 : 0xff0a0c13;
            GradientDrawable background = new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, new int[]{top, bottom});
            background.setCornerRadius(dp(4.6f));
            background.setStroke(dp(0.6f), touching || active() ? 0x7ad6e8ff : 0x21c2d9ff);
            setBackground(background);
            setScaleX(touching ? 0.96f : 1); setScaleY(touching ? 0.96f : 1);
            setSelected(active());
            invalidate();
        }

        void release() {
            handler.removeCallbacksAndMessages(this);
            if (pressedUsage != 0) keys.set(pressedUsage, GuestKeys.SCREEN, false);
            pressedUsage = 0;
            touching = false;
            refresh();
        }

        @Override public boolean onTouchEvent(MotionEvent event) {
            if (!isEnabled() || !VmKeyboardView.this.isEnabled()) return false;
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                handler.removeCallbacksAndMessages(this);
                touching = true;
                if (!modifier() && usage != 0 && usage != 0x39) {
                    // Wait for scrolling to be ruled out before holding a key.
                    handler.postAtTime(() -> {
                        if (touching) {
                            pressedUsage = actualUsage();
                            keys.set(pressedUsage, GuestKeys.SCREEN, true);
                        }
                    }, this, android.os.SystemClock.uptimeMillis() + 180);
                }
                performHapticFeedback(android.view.HapticFeedbackConstants.KEYBOARD_TAP);
                refresh();
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                boolean click = touching && action == MotionEvent.ACTION_UP &&
                    event.getX() >= 0 && event.getX() < getWidth() && event.getY() >= 0 && event.getY() < getHeight();
                boolean held = pressedUsage != 0;
                release();
                if (click) {
                    if (modifier() || usage == 0 || usage == 0x39 || !held) performClick();
                    else super.performClick();
                }
            }
            return true;
        }

        @Override public boolean performClick() {
            if (!VmKeyboardView.this.isEnabled()) return false;
            super.performClick();
            if (modifier()) keys.set(usage, GuestKeys.SCREEN, !active());
            else if (usage == 0) fn = !fn;
            else {
                release();
                if (usage == 0x39) caps = !caps;
                pressedUsage = actualUsage();
                keys.set(pressedUsage, GuestKeys.SCREEN, true);
                handler.postAtTime(this::release, this, android.os.SystemClock.uptimeMillis() + 45);
            }
            VmKeyboardView.this.refresh();
            return true;
        }

        @Override public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo info) {
            super.onInitializeAccessibilityNodeInfo(info);
            if (modifier() || usage == 0 || usage == 0x39) {
                info.setCheckable(true);
                info.setChecked(active());
            }
        }

        @Override protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            paint.setColor(Color.rgb(240, 245, 255));
            if (label.equals("Win")) {
                float x = getWidth() / 2f - dp(6), y = getHeight() / 2f - dp(6), cell = dp(5);
                for (int row = 0; row < 2; row++) for (int col = 0; col < 2; col++)
                    canvas.drawRect(x + col * dp(7), y + row * dp(7), x + col * dp(7) + cell, y + row * dp(7) + cell, paint);
            }
            if (active()) canvas.drawCircle(dp(5), dp(5), dp(1.7f), paint);
            if (label.equals("f") || label.equals("j"))
                canvas.drawRoundRect(getWidth() / 2f - dp(4), getHeight() - dp(7),
                    getWidth() / 2f + dp(4), getHeight() - dp(6), dp(1), dp(1), paint);
        }
    }
}
