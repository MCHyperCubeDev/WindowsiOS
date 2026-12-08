package org.windowsios.android;

import android.content.Context;
import android.util.AttributeSet;
import android.view.View;
import android.view.ViewGroup;
import android.widget.HorizontalScrollView;

/** Rotates the native control strip, including its scroll and touch coordinates. */
public final class VmControlBar extends ViewGroup {
    private boolean rail;
    private boolean resetScroll;

    public VmControlBar(Context context, AttributeSet attributes) {
        super(context, attributes);
    }

    void setRail(boolean value) {
        if (rail == value) return;
        rail = value;
        // Right-to-left order becomes top-to-bottom after the strip rotates.
        findViewById(R.id.controls).setLayoutDirection(rail ? LAYOUT_DIRECTION_RTL : LAYOUT_DIRECTION_LTR);
        resetScroll = true;
        requestLayout();
    }

    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        View strip = getChildAt(0);
        if (rail) {
            strip.measure(heightSpec, MeasureSpec.makeMeasureSpec(MeasureSpec.getSize(widthSpec), MeasureSpec.AT_MOST));
            setMeasuredDimension(resolveSize(strip.getMeasuredHeight(), widthSpec),
                resolveSize(strip.getMeasuredWidth(), heightSpec));
        } else {
            strip.measure(widthSpec, heightSpec);
            setMeasuredDimension(resolveSize(strip.getMeasuredWidth(), widthSpec),
                resolveSize(strip.getMeasuredHeight(), heightSpec));
        }
    }

    @Override protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
        View strip = getChildAt(0);
        strip.layout(0, 0, strip.getMeasuredWidth(), strip.getMeasuredHeight());
        strip.setPivotX(0);
        strip.setPivotY(0);
        strip.setRotation(rail ? -90 : 0);
        strip.setTranslationY(rail ? getHeight() : 0);
        if (resetScroll) {
            HorizontalScrollView scroll = (HorizontalScrollView)strip;
            scroll.scrollTo(rail ? scroll.getChildAt(0).getWidth() : 0, 0);
            resetScroll = false;
        }
    }
}
