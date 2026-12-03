package com.wheatleyinspace.draeudg;

import android.graphics.Color;
import android.os.Bundle;
import android.system.Os;
import android.view.View;
import android.view.ViewGroup;
import android.widget.RelativeLayout;
import org.libsdl.app.SDLActivity;

public class GameActivity extends SDLActivity {
    public static native void nativeSetPadState(
        int buttons, int lx, int ly, int rx, int ry, int lt, int rt);
    public static native void nativeSetCamBoost(float boost);

    private int lastLayoutW = 0, lastLayoutH = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        try {
            Os.setenv("PCRECOMP_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir, true);
        } catch (Exception ignored) {}
        super.onCreate(savedInstanceState);
        if (mLayout != null) {
            mLayout.setBackgroundColor(Color.BLACK);

            if (mSurface != null) {
                mLayout.addOnLayoutChangeListener(new View.OnLayoutChangeListener() {
                    @Override
                    public void onLayoutChange(View v, int left, int top, int right, int bottom,
                                               int oldLeft, int oldTop, int oldRight, int oldBottom) {
                        int w = right - left;
                        int h = bottom - top;
                        if (w > 0 && h > 0 && (w != lastLayoutW || h != lastLayoutH)) {
                            lastLayoutW = w;
                            lastLayoutH = h;
                            int targetW = Math.min(w, (h * 16) / 9);
                            int targetH = Math.min(h, (w * 9) / 16);
                            RelativeLayout.LayoutParams lp = new RelativeLayout.LayoutParams(targetW, targetH);
                            lp.addRule(RelativeLayout.CENTER_IN_PARENT, RelativeLayout.TRUE);
                            mSurface.setLayoutParams(lp);
                        }
                    }
                });
            }

            DualShockOverlayView overlay = new DualShockOverlayView(this);
            mLayout.addView(overlay, new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }
}
