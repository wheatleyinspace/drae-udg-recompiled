package com.wheatleyinspace.draeudg;

import android.Manifest;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.system.Os;
import android.view.View;
import android.view.ViewGroup;
import android.widget.RelativeLayout;
import org.libsdl.app.SDLActivity;

public class GameActivity extends SDLActivity {
    public static native void nativeSetPadState(
        int buttons, int lx, int ly, int rx, int ry, int lt, int rt);
    public static native void nativeSetCamBoost(float boost);
    public static native void nativeAddMouseDelta(float dx, float dy);
    public static native void nativeSetMouseCamEnabled(boolean enabled);

    private int lastLayoutW = 0, lastLayoutH = 0;
    private boolean waitingForStoragePerm = false;

    private boolean hasStoragePermission() {
        if (Build.VERSION.SDK_INT >= 30) {
            return Environment.isExternalStorageManager();
        }
        if (Build.VERSION.SDK_INT >= 23) {
            return checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
        }
        return true;
    }

    private void promptStoragePermission() {
        if (Build.VERSION.SDK_INT >= 30) {
            new AlertDialog.Builder(this)
                .setTitle("Доступ к файлам игры")
                .setMessage("Чтобы игра могла загрузить файлы из /sdcard/draeudg/, разрешите «Доступ ко всем файлам» (All files access).")
                .setCancelable(false)
                .setPositiveButton("Открыть настройки", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        waitingForStoragePerm = true;
                        try {
                            Intent i = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                            i.setData(Uri.parse("package:" + getPackageName()));
                            startActivity(i);
                        } catch (Exception e) {
                            startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                        }
                    }
                })
                .setNegativeButton("Пропустить", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        if (mSurface != null) mSurface.setVisibility(View.VISIBLE);
                    }
                })
                .show();
        } else if (Build.VERSION.SDK_INT >= 23) {
            waitingForStoragePerm = true;
            requestPermissions(new String[] {
                Manifest.permission.READ_EXTERNAL_STORAGE,
                Manifest.permission.WRITE_EXTERNAL_STORAGE
            }, 1001);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == 1001 && waitingForStoragePerm) {
            waitingForStoragePerm = false;
            if (hasStoragePermission()) {
                restartApp();
            } else if (mSurface != null) {
                mSurface.setVisibility(View.VISIBLE);
            }
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (waitingForStoragePerm && Build.VERSION.SDK_INT >= 30) {
            waitingForStoragePerm = false;
            if (hasStoragePermission()) {
                restartApp();
            } else if (mSurface != null) {
                mSurface.setVisibility(View.VISIBLE);
            }
        }
    }

    private void restartApp() {
        Intent i = getIntent();
        finish();
        startActivity(i);
        Runtime.getRuntime().exit(0);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        try {
            Os.setenv("PCRECOMP_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir, true);
        } catch (Exception ignored) {}
        super.onCreate(savedInstanceState);
        if (mLayout != null) {
            mLayout.setBackgroundColor(Color.BLACK);

            if (mSurface != null) {
                if (!hasStoragePermission()) {
                    mSurface.setVisibility(View.GONE);
                }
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

        if (!hasStoragePermission()) {
            promptStoragePermission();
        }
    }
}
