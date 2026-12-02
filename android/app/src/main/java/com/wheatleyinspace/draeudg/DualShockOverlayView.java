package com.wheatleyinspace.draeudg;

import android.app.AlertDialog;
import android.content.Context;
import android.content.DialogInterface;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.drawable.GradientDrawable;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.SystemClock;
import android.util.SparseIntArray;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RelativeLayout;
import android.widget.SeekBar;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.List;

public class DualShockOverlayView extends View implements SensorEventListener {
    private static final String PREFS_NAME = "udg_touch_cfg";

    // XInput button bitmasks
    private static final int BTN_DPAD_UP    = 0x0001;
    private static final int BTN_DPAD_DOWN  = 0x0002;
    private static final int BTN_DPAD_LEFT  = 0x0004;
    private static final int BTN_DPAD_RIGHT = 0x0008;
    private static final int BTN_START      = 0x0010; // OPTIONS
    private static final int BTN_BACK       = 0x0020; // SHARE
    private static final int BTN_L3         = 0x0040;
    private static final int BTN_R3         = 0x0080;
    private static final int BTN_L1         = 0x0100;
    private static final int BTN_R1         = 0x0200;
    private static final int BTN_A          = 0x1000; // Cross
    private static final int BTN_B          = 0x2000; // Circle
    private static final int BTN_X          = 0x4000; // Square
    private static final int BTN_Y          = 0x8000; // Triangle
    private static final int VIRT_L2        = 0x10000;
    private static final int VIRT_R2        = 0x20000;
    private static final int VIRT_TOGGLE    = 0x40000;
    private static final int VIRT_CFG       = 0x80000;

    private static final int KIND_BTN   = 0;
    private static final int KIND_STICK = 1;
    private static final int KIND_DPAD  = 2;

    private static class HudItem {
        final String id;
        final String title;
        final int kind;
        final int mask;
        final String label;
        final int color;
        final boolean isRect;
        final boolean allowCamDrag;
        final boolean canHide;
        final float defNx, defNy, baseR, baseW, baseH;
        final boolean defEnabled;

        float nx, ny, scale;
        boolean enabled;

        // Computed pixel coordinates
        float cx, cy, r, w, h;

        HudItem(String id, String title, int kind, int mask, String label, int color,
                boolean isRect, boolean allowCamDrag, boolean canHide,
                float defNx, float defNy, float baseR, float baseW, float baseH, boolean defEnabled) {
            this.id = id;
            this.title = title;
            this.kind = kind;
            this.mask = mask;
            this.label = label;
            this.color = color;
            this.isRect = isRect;
            this.allowCamDrag = allowCamDrag;
            this.canHide = canHide;
            this.defNx = defNx;
            this.defNy = defNy;
            this.baseR = baseR;
            this.baseW = baseW;
            this.baseH = baseH;
            this.defEnabled = defEnabled;
            reset();
        }

        void reset() {
            nx = defNx;
            ny = defNy;
            scale = 1.0f;
            enabled = defEnabled;
        }

        void layout(int viewW, int viewH, float u) {
            cx = nx * viewW;
            cy = ny * viewH;
            r = baseR * u * scale;
            w = baseW * u * scale;
            h = baseH * u * scale;
        }

        boolean hit(float x, float y, float pad) {
            if (!enabled) return false;
            if (isRect) {
                return x >= cx - w * 0.5f * pad && x <= cx + w * 0.5f * pad &&
                       y >= cy - h * 0.5f * pad && y <= cy + h * 0.5f * pad;
            }
            float dx = x - cx, dy = y - cy;
            return dx * dx + dy * dy <= (r * pad) * (r * pad);
        }
    }

    private final List<HudItem> items = new ArrayList<>();
    private HudItem stickItem;
    private HudItem dpadItem;

    // Floating Left Stick runtime state
    private float lsActiveCx, lsActiveCy, lsKnobX, lsKnobY;
    private int lsPointerId = -1;

    // 8-way D-Pad runtime state
    private int dpPointerId = -1;
    private int dpMask = 0;

    // Right-side follow-anchor floating camera stick (Right Stick emulation)
    private int camPointerId = -1;
    private float camAnchorX, camAnchorY, camCurX, camCurY;
    private float camUnit = 10.0f;
    private float camSens = 1.2f; // 0.25f .. 5.0f

    private final SparseIntArray ptrMasks = new SparseIntArray();
    private int curMask = 0;
    private int curLx = 0, curLy = 0;
    private int touchRx = 0, touchRy = 0;
    private int gyroRx = 0, gyroRy = 0;
    private boolean overlayVisible = true;

    // Smart AIM (L2): hold = release on lift; quick tap = lock ON until FIRE release or tap AIM again
    private boolean aimLocked = false;
    private boolean aimWasLockedAtDown = false;
    private int aimDownPid = -1;
    private long aimDownTime = 0;
    private float aimDownX = 0, aimDownY = 0;
    private boolean aimMoved = false;

    // Gyroscope aiming: 0 = Off, 1 = Only while Aiming (L2), 2 = Always On
    private static final int GYRO_OFF    = 0;
    private static final int GYRO_AIM    = 1;
    private static final int GYRO_ALWAYS = 2;
    private int gyroMode = GYRO_AIM;
    private float gyroSens = 1.0f; // 0.25f .. 3.0f
    private SensorManager sensorManager;
    private Sensor gyroSensor;

    // Layout & sensitivity editor state
    private boolean editMode = false;
    private HudItem selectedItem = null;
    private int dragPointerId = -1;
    private float dragOffX, dragOffY;
    private LinearLayout editorBar = null;
    private TextView txtSelName, txtSizeVal, txtSensVal, txtGyroVal;
    private SeekBar seekSize, seekSens, seekGyro;
    private Button btnHideItem, btnGyroMode;

    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint symPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path triPath = new Path();

    public DualShockOverlayView(Context ctx) {
        super(ctx);
        strokePaint.setStyle(Paint.Style.STROKE);
        textPaint.setTextAlign(Paint.Align.CENTER);
        symPaint.setStyle(Paint.Style.STROKE);
        symPaint.setStrokeCap(Paint.Cap.ROUND);
        symPaint.setStrokeJoin(Paint.Join.ROUND);

        initItems();
        loadConfig();
        sensorManager = (SensorManager) ctx.getSystemService(Context.SENSOR_SERVICE);
        if (sensorManager != null) {
            gyroSensor = sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        updateGyroListener();
    }

    @Override
    protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        if (sensorManager != null) sensorManager.unregisterListener(this);
    }

    private void updateGyroListener() {
        if (sensorManager == null || gyroSensor == null) return;
        sensorManager.unregisterListener(this);
        if (gyroMode != GYRO_OFF) {
            sensorManager.registerListener(this, gyroSensor, SensorManager.SENSOR_DELAY_GAME);
        } else {
            gyroRx = 0;
            gyroRy = 0;
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {}

    @Override
    public void onSensorChanged(SensorEvent event) {
        if (editMode || gyroMode == GYRO_OFF) return;
        boolean aimActive = (curMask & VIRT_L2) != 0;
        if (gyroMode == GYRO_AIM && !aimActive) {
            if (gyroRx != 0 || gyroRy != 0) {
                gyroRx = 0;
                gyroRy = 0;
                pushState();
            }
            return;
        }

        int rot = Surface.ROTATION_90;
        WindowManager wm = (WindowManager) getContext().getSystemService(Context.WINDOW_SERVICE);
        if (wm != null && wm.getDefaultDisplay() != null) {
            rot = wm.getDefaultDisplay().getRotation();
        }
        float vx = event.values[0];
        float vy = event.values[1];
        float yaw, pitch;
        if (rot == Surface.ROTATION_270) {
            yaw = vx;
            pitch = -vy;
        } else {
            yaw = -vx;
            pitch = vy;
        }

        float mag = (float) Math.hypot(yaw, pitch);
        final float handNoise = 0.045f; // rad/s tremor filter
        if (mag < handNoise) {
            if (gyroRx != 0 || gyroRy != 0) {
                gyroRx = 0;
                gyroRy = 0;
                pushState();
            }
            return;
        }

        final float deadzone = 9500.0f;
        float maxRate = 2.0f / gyroSens;
        float norm = Math.min(1.0f, (mag - handNoise) / Math.max(0.2f, maxRate));
        float outMag = deadzone + (32767.0f - deadzone) * norm;

        int nrx = Math.max(-32767, Math.min(32767, Math.round((yaw / mag) * outMag)));
        int nry = Math.max(-32767, Math.min(32767, Math.round((pitch / mag) * outMag)));
        if (nrx != gyroRx || nry != gyroRy) {
            gyroRx = nrx;
            gyroRy = nry;
            pushState();
        }
    }

    private void initItems() {
        // Movement stick & 8-way D-Pad
        stickItem = new HudItem("ls", "L-Stick (Ходьба)", KIND_STICK, 0, "L", Color.LTGRAY,
                false, false, true, 0.14f, 0.75f, 11.2f, 0, 0, true);
        dpadItem  = new HudItem("dpad", "Крестовина (D-Pad)", KIND_DPAD, 0, "DPAD", Color.WHITE,
                false, false, true, 0.10f, 0.34f, 10.8f, 0, 0, true);
        items.add(stickItem);
        items.add(dpadItem);

        // AIM (L2) on LEFT side, FIRE (R2) on RIGHT side
        items.add(new HudItem("aim", "AIM (L2 Прицел)", KIND_BTN, VIRT_L2, "AIM", Color.rgb(90, 220, 255),
                false, true, true, 0.25f, 0.36f, 6.2f, 0, 0, true));
        items.add(new HudItem("fire", "FIRE (R2 Огонь)", KIND_BTN, VIRT_R2, "FIRE", Color.rgb(255, 165, 50),
                false, true, true, 0.74f, 0.54f, 6.8f, 0, 0, true));
        items.add(new HudItem("fire2", "FIRE #2 (Доп. огонь)", KIND_BTN, VIRT_R2, "FIRE", Color.rgb(255, 140, 40),
                false, true, true, 0.25f, 0.56f, 6.0f, 0, 0, false));

        // PS4 Face Buttons (bottom-right)
        items.add(new HudItem("tri", "△ (Геноцид Джек)", KIND_BTN, BTN_Y, "△", Color.rgb(76, 217, 100),
                false, false, true, 0.86f, 0.60f, 5.8f, 0, 0, true));
        items.add(new HudItem("cir", "○ (Бег / Назад)", KIND_BTN, BTN_B, "○", Color.rgb(255, 69, 58),
                false, false, true, 0.93f, 0.72f, 5.8f, 0, 0, true));
        items.add(new HudItem("crs", "✕ (ОК)", KIND_BTN, BTN_A, "✕", Color.rgb(90, 170, 255),
                false, false, true, 0.86f, 0.84f, 5.8f, 0, 0, true));
        items.add(new HudItem("sqr", "□ (Правдопуля)", KIND_BTN, BTN_X, "□", Color.rgb(255, 105, 180),
                false, false, true, 0.79f, 0.72f, 5.8f, 0, 0, true));

        // Top bar
        items.add(new HudItem("l1", "L1", KIND_BTN, BTN_L1, "L1", Color.WHITE,
                true, false, true, 0.08f, 0.065f, 0, 10.5f, 5.6f, true));
        items.add(new HudItem("l3", "L3", KIND_BTN, BTN_L3, "L3", Color.LTGRAY,
                true, false, true, 0.19f, 0.065f, 0, 8.5f, 5.6f, true));
        items.add(new HudItem("share", "SHARE", KIND_BTN, BTN_BACK, "SHARE", Color.LTGRAY,
                true, false, true, 0.30f, 0.065f, 0, 9.5f, 5.6f, true));
        items.add(new HudItem("pad", "PAD (Скрыть)", KIND_BTN, VIRT_TOGGLE, "PAD", Color.YELLOW,
                true, false, false, 0.42f, 0.065f, 0, 8.0f, 5.6f, true));
        items.add(new HudItem("cfg", "CFG (Настройка)", KIND_BTN, VIRT_CFG, "CFG", Color.rgb(120, 255, 170),
                true, false, false, 0.52f, 0.065f, 0, 8.0f, 5.6f, true));
        items.add(new HudItem("options", "OPTIONS (Скип/Меню)", KIND_BTN, BTN_START, "OPTIONS", Color.LTGRAY,
                true, false, true, 0.65f, 0.065f, 0, 12.0f, 5.6f, true));
        items.add(new HudItem("r3", "R3 (Сброс камеры)", KIND_BTN, BTN_R3, "R3", Color.LTGRAY,
                true, false, true, 0.79f, 0.065f, 0, 9.0f, 5.6f, true));
        items.add(new HudItem("r1", "R1", KIND_BTN, BTN_R1, "R1", Color.WHITE,
                true, false, true, 0.91f, 0.065f, 0, 10.5f, 5.6f, true));
    }

    private void layoutAll() {
        int w = getWidth(), h = getHeight();
        if (w <= 0 || h <= 0) return;
        float u = Math.min(w, h) / 100.0f;
        camUnit = u;
        for (HudItem it : items) it.layout(w, h, u);
        if (lsPointerId == -1) {
            lsActiveCx = stickItem.cx;
            lsActiveCy = stickItem.cy;
            lsKnobX = lsActiveCx;
            lsKnobY = lsActiveCy;
        }
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        layoutAll();
    }

    private void loadConfig() {
        SharedPreferences sp = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        camSens = Math.max(0.25f, Math.min(5.0f, sp.getFloat("cam_sens", 1.2f)));
        gyroMode = Math.max(0, Math.min(2, sp.getInt("gyro_mode", GYRO_AIM)));
        gyroSens = Math.max(0.25f, Math.min(3.0f, sp.getFloat("gyro_sens", 1.0f)));
        for (HudItem it : items) {
            it.nx = sp.getFloat("item_" + it.id + "_x", it.defNx);
            it.ny = sp.getFloat("item_" + it.id + "_y", it.defNy);
            it.scale = Math.max(0.5f, Math.min(2.0f, sp.getFloat("item_" + it.id + "_s", 1.0f)));
            it.enabled = it.canHide ? sp.getBoolean("item_" + it.id + "_e", it.defEnabled) : true;
        }
        GameActivity.nativeSetCamBoost(Math.max(0.8f, camSens * 2.2f));
    }

    private void saveConfig() {
        SharedPreferences.Editor ed = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit();
        ed.putFloat("cam_sens", camSens);
        ed.putInt("gyro_mode", gyroMode);
        ed.putFloat("gyro_sens", gyroSens);
        for (HudItem it : items) {
            ed.putFloat("item_" + it.id + "_x", it.nx);
            ed.putFloat("item_" + it.id + "_y", it.ny);
            ed.putFloat("item_" + it.id + "_s", it.scale);
            ed.putBoolean("item_" + it.id + "_e", it.enabled);
        }
        ed.apply();
    }

    private void enterEditMode() {
        editMode = true;
        clearActiveInput();
        if (selectedItem == null || !selectedItem.enabled) {
            selectedItem = items.get(3); // FIRE by default
        }
        showEditorBar();
        invalidate();
    }

    private void exitEditMode(boolean save) {
        editMode = false;
        dragPointerId = -1;
        if (save) saveConfig();
        hideEditorBar();
        invalidate();
    }

    private void clearActiveInput() {
        lsPointerId = -1; dpPointerId = -1; camPointerId = -1; aimDownPid = -1;
        curLx = 0; curLy = 0; touchRx = 0; touchRy = 0; gyroRx = 0; gyroRy = 0; dpMask = 0;
        aimLocked = false;
        ptrMasks.clear();
        curMask = 0;
        lsActiveCx = stickItem.cx;
        lsActiveCy = stickItem.cy;
        lsKnobX = lsActiveCx;
        lsKnobY = lsActiveCy;
        pushState();
    }

    private void showEditorBar() {
        if (editorBar != null) return;
        final ViewGroup parent = (ViewGroup) getParent();
        if (parent == null) return;

        Context ctx = getContext();
        float d = ctx.getResources().getDisplayMetrics().density;

        editorBar = new LinearLayout(ctx);
        editorBar.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (8 * d);
        editorBar.setPadding(pad, (int) (6 * d), pad, (int) (6 * d));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.argb(225, 22, 24, 30));
        bg.setCornerRadius(12 * d);
        bg.setStroke((int) (1.5f * d), Color.argb(180, 120, 255, 170));
        editorBar.setBackground(bg);

        // Row 1: Selected item + Size slider + Hide button
        LinearLayout row1 = new LinearLayout(ctx);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        row1.setGravity(Gravity.CENTER_VERTICAL);

        txtSelName = new TextView(ctx);
        txtSelName.setTextColor(Color.YELLOW);
        txtSelName.setTextSize(12);
        txtSelName.setPadding(0, 0, (int) (8 * d), 0);
        row1.addView(txtSelName);

        txtSizeVal = new TextView(ctx);
        txtSizeVal.setTextColor(Color.WHITE);
        txtSizeVal.setTextSize(12);
        row1.addView(txtSizeVal);

        seekSize = new SeekBar(ctx);
        seekSize.setMax(150); // 50% .. 200%
        seekSize.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int p, boolean fromUser) {
                if (fromUser && selectedItem != null) {
                    selectedItem.scale = (50 + p) / 100.0f;
                    layoutAll();
                    updateEditorLabels();
                    invalidate();
                }
            }
            @Override public void onStartTrackingTouch(SeekBar sb) {}
            @Override public void onStopTrackingTouch(SeekBar sb) {}
        });
        row1.addView(seekSize, new LinearLayout.LayoutParams((int) (120 * d), ViewGroup.LayoutParams.WRAP_CONTENT));

        btnHideItem = makeSmallBtn(ctx, "Убрать", Color.rgb(255, 100, 90), new OnClickListener() {
            @Override public void onClick(View v) {
                if (selectedItem != null && selectedItem.canHide) {
                    selectedItem.enabled = false;
                    selectedItem = null;
                    // Left Stick & 8-way D-Pad
        for (HudItem it : items) {
                        if (it.enabled) { selectedItem = it; break; }
                    }
                    updateEditorLabels();
                    invalidate();
                }
            }
        });
        row1.addView(btnHideItem);
        editorBar.addView(row1);

        // Row 2: Sensitivity slider + Add/Remove + Reset + Done
        LinearLayout row2 = new LinearLayout(ctx);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        row2.setGravity(Gravity.CENTER_VERTICAL);
        row2.setPadding(0, (int) (4 * d), 0, 0);

        txtSensVal = new TextView(ctx);
        txtSensVal.setTextColor(Color.rgb(90, 220, 255));
        txtSensVal.setTextSize(12);
        row2.addView(txtSensVal);

        seekSens = new SeekBar(ctx);
        seekSens.setMax(475); // 25% .. 500%
        seekSens.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int p, boolean fromUser) {
                if (fromUser) {
                    camSens = (25 + p) / 100.0f;
                    GameActivity.nativeSetCamBoost(Math.max(0.8f, camSens * 2.2f));
                    updateEditorLabels();
                }
            }
            @Override public void onStartTrackingTouch(SeekBar sb) {}
            @Override public void onStopTrackingTouch(SeekBar sb) {}
        });
        row2.addView(seekSens, new LinearLayout.LayoutParams((int) (120 * d), ViewGroup.LayoutParams.WRAP_CONTENT));

        row2.addView(makeSmallBtn(ctx, "+ Кнопки", Color.rgb(120, 200, 255), new OnClickListener() {
            @Override public void onClick(View v) { showToggleButtonsDialog(); }
        }));
        row2.addView(makeSmallBtn(ctx, "Сброс", Color.LTGRAY, new OnClickListener() {
            @Override public void onClick(View v) {
                camSens = 1.2f;
                gyroMode = GYRO_AIM;
                gyroSens = 1.0f;
                GameActivity.nativeSetCamBoost(Math.max(0.8f, camSens * 2.2f));
                for (HudItem it : items) it.reset();
                layoutAll();
                updateGyroListener();
                updateEditorLabels();
                invalidate();
            }
        }));
        row2.addView(makeSmallBtn(ctx, "Готово", Color.rgb(100, 235, 130), new OnClickListener() {
            @Override public void onClick(View v) { exitEditMode(true); }
        }));
        editorBar.addView(row2);

        // Row 3: Gyroscope mode & sensitivity
        LinearLayout row3 = new LinearLayout(ctx);
        row3.setOrientation(LinearLayout.HORIZONTAL);
        row3.setGravity(Gravity.CENTER_VERTICAL);
        row3.setPadding(0, (int) (4 * d), 0, 0);

        btnGyroMode = makeSmallBtn(ctx, "Гиро: Прицел", Color.rgb(150, 255, 220), new OnClickListener() {
            @Override public void onClick(View v) {
                gyroMode = (gyroMode + 1) % 3;
                updateGyroListener();
                updateEditorLabels();
            }
        });
        ((LinearLayout.LayoutParams) btnGyroMode.getLayoutParams()).leftMargin = 0;
        row3.addView(btnGyroMode);

        txtGyroVal = new TextView(ctx);
        txtGyroVal.setTextColor(Color.rgb(150, 255, 220));
        txtGyroVal.setTextSize(12);
        txtGyroVal.setPadding((int) (8 * d), 0, 0, 0);
        row3.addView(txtGyroVal);

        seekGyro = new SeekBar(ctx);
        seekGyro.setMax(275); // 25% .. 300%
        seekGyro.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int p, boolean fromUser) {
                if (fromUser) {
                    gyroSens = (25 + p) / 100.0f;
                    updateEditorLabels();
                }
            }
            @Override public void onStartTrackingTouch(SeekBar sb) {}
            @Override public void onStopTrackingTouch(SeekBar sb) {}
        });
        row3.addView(seekGyro, new LinearLayout.LayoutParams((int) (120 * d), ViewGroup.LayoutParams.WRAP_CONTENT));
        editorBar.addView(row3);

        RelativeLayout.LayoutParams lp = new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.addRule(RelativeLayout.ALIGN_PARENT_BOTTOM, RelativeLayout.TRUE);
        lp.addRule(RelativeLayout.CENTER_HORIZONTAL, RelativeLayout.TRUE);
        lp.bottomMargin = (int) (10 * d);
        parent.addView(editorBar, lp);
        updateEditorLabels();
    }

    private Button makeSmallBtn(Context ctx, String text, int textColor, OnClickListener l) {
        float d = ctx.getResources().getDisplayMetrics().density;
        Button b = new Button(ctx);
        b.setText(text);
        b.setTextColor(textColor);
        b.setTextSize(11);
        b.setAllCaps(false);
        b.setPadding((int) (8 * d), (int) (2 * d), (int) (8 * d), (int) (2 * d));
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setBackgroundColor(Color.argb(180, 42, 46, 58));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = (int) (5 * d);
        b.setLayoutParams(lp);
        b.setOnClickListener(l);
        return b;
    }

    private void updateEditorLabels() {
        if (editorBar == null) return;
        if (selectedItem != null) {
            txtSelName.setText(selectedItem.title);
            int pct = Math.round(selectedItem.scale * 100);
            txtSizeVal.setText("Раз: " + pct + "%");
            seekSize.setEnabled(true);
            seekSize.setProgress(Math.max(0, Math.min(150, pct - 50)));
            btnHideItem.setEnabled(selectedItem.canHide);
            btnHideItem.setAlpha(selectedItem.canHide ? 1.0f : 0.4f);
        } else {
            txtSelName.setText("Нажми на кнопку");
            txtSizeVal.setText("Раз: -");
            seekSize.setEnabled(false);
            btnHideItem.setEnabled(false);
        }
        int spct = Math.round(camSens * 100);
        txtSensVal.setText("Сенса: " + spct + "%");
        seekSens.setProgress(Math.max(0, Math.min(475, spct - 25)));

        String gLabel = gyroMode == GYRO_OFF ? "Гиро: Выкл" : (gyroMode == GYRO_AIM ? "Гиро: Прицел" : "Гиро: Всегда");
        btnGyroMode.setText(gLabel);
        int gpct = Math.round(gyroSens * 100);
        txtGyroVal.setText(gpct + "%");
        seekGyro.setEnabled(gyroMode != GYRO_OFF);
        seekGyro.setProgress(Math.max(0, Math.min(275, gpct - 25)));
    }

    private void showToggleButtonsDialog() {
        final List<HudItem> hideable = new ArrayList<>();
        // Left Stick & 8-way D-Pad
        for (HudItem it : items) {
            if (it.canHide) hideable.add(it);
        }
        String[] names = new String[hideable.size()];
        boolean[] checked = new boolean[hideable.size()];
        for (int i = 0; i < hideable.size(); i++) {
            names[i] = hideable.get(i).title;
            checked[i] = hideable.get(i).enabled;
        }
        new AlertDialog.Builder(getContext())
            .setTitle("Добавить / Убрать элементы")
            .setMultiChoiceItems(names, checked, new DialogInterface.OnMultiChoiceClickListener() {
                @Override public void onClick(DialogInterface dlg, int which, boolean isChecked) {
                    hideable.get(which).enabled = isChecked;
                    if (isChecked) selectedItem = hideable.get(which);
                    layoutAll();
                    updateEditorLabels();
                    invalidate();
                }
            })
            .setPositiveButton("ОК", null)
            .show();
    }

    private void hideEditorBar() {
        if (editorBar != null) {
            ViewGroup parent = (ViewGroup) editorBar.getParent();
            if (parent != null) parent.removeView(editorBar);
            editorBar = null;
        }
    }

    private void drawFaceSymbol(Canvas canvas, HudItem b, float strokeW) {
        symPaint.setColor(b.color);
        symPaint.setAlpha(215);
        symPaint.setStrokeWidth(strokeW);
        float sr = b.r * 0.44f;
        if (b.mask == BTN_B) {
            canvas.drawCircle(b.cx, b.cy, sr, symPaint);
        } else if (b.mask == BTN_A) {
            canvas.drawLine(b.cx - sr, b.cy - sr, b.cx + sr, b.cy + sr, symPaint);
            canvas.drawLine(b.cx + sr, b.cy - sr, b.cx - sr, b.cy + sr, symPaint);
        } else if (b.mask == BTN_X) {
            canvas.drawRect(b.cx - sr, b.cy - sr, b.cx + sr, b.cy + sr, symPaint);
        } else if (b.mask == BTN_Y) {
            triPath.reset();
            triPath.moveTo(b.cx, b.cy - sr * 1.05f);
            triPath.lineTo(b.cx + sr * 0.95f, b.cy + sr * 0.78f);
            triPath.lineTo(b.cx - sr * 0.95f, b.cy + sr * 0.78f);
            triPath.close();
            canvas.drawPath(triPath, symPaint);
        }
    }

    private void drawDpadDisc(Canvas canvas, HudItem d, float u) {
        fillPaint.setColor(Color.argb(60, 18, 20, 26));
        strokePaint.setColor(Color.argb(120, 210, 220, 235));
        strokePaint.setStrokeWidth(u * 0.35f);
        canvas.drawCircle(d.cx, d.cy, d.r, fillPaint);
        canvas.drawCircle(d.cx, d.cy, d.r, strokePaint);

        float arm = d.r * 0.62f;
        float indR = d.r * 0.24f;
        int[][] dirs = {
            { BTN_DPAD_UP,    0, -1 },
            { BTN_DPAD_DOWN,  0,  1 },
            { BTN_DPAD_LEFT, -1,  0 },
            { BTN_DPAD_RIGHT, 1,  0 }
        };
        String[] labels = { "▲", "▼", "◀", "▶" };
        textPaint.setTextSize(u * 2.7f * d.scale);
        for (int i = 0; i < 4; i++) {
            float ix = d.cx + dirs[i][1] * arm;
            float iy = d.cy + dirs[i][2] * arm;
            boolean active = (dpMask & dirs[i][0]) != 0;
            if (active) {
                fillPaint.setColor(Color.argb(170, 255, 255, 255));
                canvas.drawCircle(ix, iy, indR, fillPaint);
            }
            textPaint.setColor(active ? Color.BLACK : Color.argb(200, 235, 240, 250));
            canvas.drawText(labels[i], ix, iy + u * 0.95f * d.scale, textPaint);
        }
    }

    private void drawStick(Canvas canvas, float cx, float cy, float r, float kx, float ky, float u) {
        fillPaint.setColor(Color.argb(55, 18, 20, 26));
        strokePaint.setColor(Color.argb(115, 200, 210, 230));
        strokePaint.setStrokeWidth(u * 0.35f);
        canvas.drawCircle(cx, cy, r, fillPaint);
        canvas.drawCircle(cx, cy, r, strokePaint);

        float kr = r * 0.44f;
        fillPaint.setColor(Color.argb(125, 220, 225, 240));
        canvas.drawCircle(kx, ky, kr, fillPaint);
        canvas.drawCircle(kx, ky, kr, strokePaint);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (getWidth() <= 0 || getHeight() <= 0) return;
        float u = Math.min(getWidth(), getHeight()) / 100.0f;

        if (!overlayVisible && !editMode) {
            for (HudItem b : items) {
                if (b.mask == VIRT_TOGGLE) {
                    fillPaint.setColor(Color.argb(70, 20, 20, 20));
                    canvas.drawRoundRect(b.cx - b.w * 0.5f, b.cy - b.h * 0.5f,
                                         b.cx + b.w * 0.5f, b.cy + b.h * 0.5f, u * 1.5f, u * 1.5f, fillPaint);
                    textPaint.setColor(Color.argb(140, 255, 255, 0));
                    textPaint.setTextSize(u * 2.4f * b.scale);
                    canvas.drawText("PAD", b.cx, b.cy + u * 0.85f * b.scale, textPaint);
                }
            }
            return;
        }

        if (editMode) {
            fillPaint.setColor(Color.argb(90, 0, 0, 0));
            canvas.drawRect(0, 0, getWidth(), getHeight(), fillPaint);
        }

        // Left Stick & 8-way D-Pad
        for (HudItem it : items) {
            if (!it.enabled) continue;
            if (it.kind == KIND_STICK) {
                drawStick(canvas, lsActiveCx, lsActiveCy, it.r, lsKnobX, lsKnobY, u);
            } else if (it.kind == KIND_DPAD) {
                drawDpadDisc(canvas, it, u);
            } else {
                boolean pressed = (curMask & it.mask) != 0;
                fillPaint.setColor(pressed ? Color.argb(145, 255, 255, 255) : Color.argb(75, 18, 20, 26));
                strokePaint.setStrokeWidth(u * 0.35f);
                strokePaint.setColor(Color.argb(pressed ? 225 : 130,
                        Color.red(it.color), Color.green(it.color), Color.blue(it.color)));

                if (it.isRect) {
                    float rad = u * 1.6f * it.scale;
                    canvas.drawRoundRect(it.cx - it.w * 0.5f, it.cy - it.h * 0.5f,
                                         it.cx + it.w * 0.5f, it.cy + it.h * 0.5f, rad, rad, fillPaint);
                    canvas.drawRoundRect(it.cx - it.w * 0.5f, it.cy - it.h * 0.5f,
                                         it.cx + it.w * 0.5f, it.cy + it.h * 0.5f, rad, rad, strokePaint);
                    textPaint.setColor(Color.argb(215, Color.red(it.color), Color.green(it.color), Color.blue(it.color)));
                    textPaint.setTextSize(u * 2.3f * it.scale);
                    canvas.drawText(it.label, it.cx, it.cy + u * 0.85f * it.scale, textPaint);
                } else {
                    canvas.drawCircle(it.cx, it.cy, it.r, fillPaint);
                    canvas.drawCircle(it.cx, it.cy, it.r, strokePaint);
                    if (it.mask == BTN_A || it.mask == BTN_B || it.mask == BTN_X || it.mask == BTN_Y) {
                        drawFaceSymbol(canvas, it, u * 0.65f * it.scale);
                    } else {
                        textPaint.setColor(Color.argb(220, Color.red(it.color), Color.green(it.color), Color.blue(it.color)));
                        textPaint.setTextSize(u * 2.6f * it.scale);
                        canvas.drawText(it.label, it.cx, it.cy + u * 0.9f * it.scale, textPaint);
                    }
                }
            }

            if (editMode && it == selectedItem) {
                strokePaint.setColor(Color.YELLOW);
                strokePaint.setStrokeWidth(u * 0.6f);
                if (it.isRect) {
                    canvas.drawRect(it.cx - it.w * 0.56f, it.cy - it.h * 0.62f,
                                    it.cx + it.w * 0.56f, it.cy + it.h * 0.62f, strokePaint);
                } else {
                    canvas.drawCircle(it.cx, it.cy, it.r * 1.12f, strokePaint);
                }
            }
        }
        if (camPointerId != -1 && !editMode) {
            drawStick(canvas, camAnchorX, camAnchorY, getCamMaxR(), camCurX, camCurY, u);
        }
    }

    private float getCamMaxR() {
        return Math.max(camUnit * 2.5f, Math.min(camUnit * 22.0f, (camUnit * 9.5f) / camSens));
    }

    private void updateLeftStick(float x, float y) {
        float r = stickItem.r;
        float dx = x - lsActiveCx, dy = y - lsActiveCy;
        float dist = (float) Math.hypot(dx, dy);
        if (dist > r && dist > 0.001f) {
            dx = dx * r / dist;
            dy = dy * r / dist;
        }
        curLx = Math.max(-32767, Math.min(32767, Math.round((dx / r) * 32767.0f)));
        curLy = Math.max(-32767, Math.min(32767, Math.round((-dy / r) * 32767.0f)));
        lsKnobX = lsActiveCx + dx;
        lsKnobY = lsActiveCy + dy;
    }

    private int computeDpadMask(float x, float y) {
        float dx = x - dpadItem.cx, dy = y - dpadItem.cy;
        float dist = (float) Math.hypot(dx, dy);
        if (dist < dpadItem.r * 0.20f) return 0;
        double deg = Math.toDegrees(Math.atan2(dy, dx));
        int m = 0;
        if (deg >= -67.5 && deg <= 67.5)    m |= BTN_DPAD_RIGHT;
        if (deg >= 112.5 || deg <= -112.5)  m |= BTN_DPAD_LEFT;
        if (deg >= 22.5 && deg <= 157.5)    m |= BTN_DPAD_DOWN;
        if (deg <= -22.5 && deg >= -157.5)  m |= BTN_DPAD_UP;
        return m;
    }

    private void updateCameraStick(float x, float y) {
        float maxR = getCamMaxR();
        float dx = x - camAnchorX;
        float dy = y - camAnchorY;
        float dist = (float) Math.hypot(dx, dy);

        // Follow-anchor: if dragged beyond maxR, pull anchor along so reversing direction is instant
        if (dist > maxR && dist > 0.001f) {
            camAnchorX = x - (dx / dist) * maxR;
            camAnchorY = y - (dy / dist) * maxR;
            dx = x - camAnchorX;
            dy = y - camAnchorY;
            dist = maxR;
        }
        camCurX = x;
        camCurY = y;

        float rest = camUnit * 0.35f;
        if (dist < rest) {
            touchRx = 0;
            touchRy = 0;
            return;
        }

        final float deadzone = 9500.0f;
        float norm = Math.min(1.0f, (dist - rest) / Math.max(1.0f, maxR - rest));
        float outMag = deadzone + (32767.0f - deadzone) * norm;

        touchRx = Math.max(-32767, Math.min(32767, Math.round((dx / dist) * outMag)));
        touchRy = Math.max(-32767, Math.min(32767, Math.round((-dy / dist) * outMag)));
    }

    private boolean handleEditTouch(MotionEvent ev) {
        int action = ev.getActionMasked();
        int idx = ev.getActionIndex();
        int pid = ev.getPointerId(idx);

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            float x = ev.getX(idx), y = ev.getY(idx);
            // Pick closest matching enabled item (buttons first, then stick/dpad)
            HudItem hit = null;
            for (int i = items.size() - 1; i >= 0; i--) {
                HudItem it = items.get(i);
                if (it.hit(x, y, 1.15f)) { hit = it; break; }
            }
            if (hit != null) {
                selectedItem = hit;
                dragPointerId = pid;
                dragOffX = x - hit.cx;
                dragOffY = y - hit.cy;
                updateEditorLabels();
                invalidate();
            }
            return true;
        }
        if (action == MotionEvent.ACTION_MOVE && dragPointerId != -1 && selectedItem != null) {
            int pIdx = ev.findPointerIndex(dragPointerId);
            if (pIdx >= 0 && getWidth() > 0 && getHeight() > 0) {
                float nx = (ev.getX(pIdx) - dragOffX) / getWidth();
                float ny = (ev.getY(pIdx) - dragOffY) / getHeight();
                selectedItem.nx = Math.max(0.03f, Math.min(0.97f, nx));
                selectedItem.ny = Math.max(0.04f, Math.min(0.96f, ny));
                layoutAll();
                invalidate();
            }
            return true;
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_CANCEL) {
            if (pid == dragPointerId || action == MotionEvent.ACTION_CANCEL) {
                dragPointerId = -1;
            }
            return true;
        }
        return true;
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        if (editMode) return handleEditTouch(ev);

        int action = ev.getActionMasked();
        int idx = ev.getActionIndex();
        int pid = ev.getPointerId(idx);

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            float x = ev.getX(idx), y = ev.getY(idx);
            if (!overlayVisible) {
                for (HudItem b : items) {
                    if (b.mask == VIRT_TOGGLE && b.hit(x, y, 1.15f)) {
                        overlayVisible = true;
                        invalidate();
                        return true;
                    }
                }
                return false;
            }

            // 1. Buttons
            int hitMask = 0;
            boolean startsCamDrag = false;
            for (HudItem b : items) {
                if (b.kind == KIND_BTN && b.hit(x, y, 1.15f)) {
                    hitMask |= b.mask;
                    if (b.allowCamDrag) startsCamDrag = true;
                }
            }
            if (hitMask != 0) {
                if ((hitMask & VIRT_CFG) != 0) {
                    enterEditMode();
                    return true;
                }
                if ((hitMask & VIRT_TOGGLE) != 0) {
                    overlayVisible = false;
                    invalidate();
                    return true;
                }
                ptrMasks.put(pid, hitMask);
                if ((hitMask & VIRT_L2) != 0 && aimDownPid == -1) {
                    aimDownPid = pid;
                    aimDownTime = SystemClock.uptimeMillis();
                    aimDownX = x;
                    aimDownY = y;
                    aimMoved = false;
                    aimWasLockedAtDown = aimLocked;
                }
                if (startsCamDrag && camPointerId == -1) {
                    camPointerId = pid;
                    camAnchorX = x;
                    camAnchorY = y;
                    camCurX = x;
                    camCurY = y;
                }
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }

            // 2. 8-way D-Pad
            if (dpPointerId == -1 && dpadItem.hit(x, y, 1.15f)) {
                dpPointerId = pid;
                dpMask = computeDpadMask(x, y);
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }

            // 3. Floating Left Stick (if enabled)
            if (lsPointerId == -1 && stickItem.enabled &&
                (stickItem.hit(x, y, 1.25f) || (x < getWidth() * 0.44f && y > getHeight() * 0.46f))) {
                lsPointerId = pid;
                lsActiveCx = Math.max(stickItem.r * 1.05f, Math.min(getWidth() * 0.38f, x));
                lsActiveCy = Math.max(getHeight() * 0.48f, Math.min(getHeight() - stickItem.r * 1.05f, y));
                updateLeftStick(x, y);
                pushState();
                invalidate();
                return true;
            }

            // 4. Right-half Follow-Anchor Camera Stick
            if (camPointerId == -1 && x >= getWidth() * 0.44f) {
                camPointerId = pid;
                camAnchorX = x;
                camAnchorY = y;
                camCurX = x;
                camCurY = y;
                invalidate();
                return true;
            }
            return false;
        }

        if (action == MotionEvent.ACTION_MOVE) {
            boolean changed = false;
            for (int i = 0; i < ev.getPointerCount(); i++) {
                int p = ev.getPointerId(i);
                float x = ev.getX(i), y = ev.getY(i);
                if (p == lsPointerId) {
                    updateLeftStick(x, y);
                    changed = true;
                } else if (p == dpPointerId) {
                    int nm = computeDpadMask(x, y);
                    if (nm != dpMask) {
                        dpMask = nm;
                        changed = true;
                    }
                }
                if (p == aimDownPid && Math.hypot(x - aimDownX, y - aimDownY) > camUnit * 1.2f) {
                    aimMoved = true;
                }
                if (p == camPointerId) {
                    updateCameraStick(x, y);
                    changed = true;
                }
                if (ptrMasks.indexOfKey(p) >= 0 && p != camPointerId) {
                    int hitMask = 0;
                    for (HudItem b : items) {
                        if (b.kind == KIND_BTN && b.mask != VIRT_TOGGLE && b.mask != VIRT_CFG && b.hit(x, y, 1.15f)) {
                            hitMask |= b.mask;
                        }
                    }
                    ptrMasks.put(p, hitMask);
                    changed = true;
                }
            }
            if (changed) {
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }
            return false;
        }

        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_CANCEL) {
            boolean handled = false;
            if (action == MotionEvent.ACTION_CANCEL) {
                clearActiveInput();
                handled = true;
            } else {
                if (pid == lsPointerId) {
                    lsPointerId = -1;
                    lsActiveCx = stickItem.cx; lsActiveCy = stickItem.cy;
                    lsKnobX = lsActiveCx; lsKnobY = lsActiveCy;
                    curLx = 0; curLy = 0;
                    handled = true;
                }
                if (pid == dpPointerId) {
                    dpPointerId = -1;
                    dpMask = 0;
                    handled = true;
                }
                if (pid == camPointerId) {
                    camPointerId = -1;
                    touchRx = 0; touchRy = 0;
                    handled = true;
                }
                if (pid == aimDownPid) {
                    long heldMs = SystemClock.uptimeMillis() - aimDownTime;
                    if (heldMs < 240 && !aimMoved) {
                        aimLocked = !aimWasLockedAtDown;
                    } else {
                        aimLocked = false;
                    }
                    aimDownPid = -1;
                    handled = true;
                }
                if (ptrMasks.indexOfKey(pid) >= 0) {
                    int releasedMask = ptrMasks.get(pid);
                    ptrMasks.delete(pid);
                    if ((releasedMask & VIRT_R2) != 0) {
                        aimLocked = false;
                    }
                    handled = true;
                }
            }
            if (handled) {
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }
        }
        return false;
    }

    private void recomputeMask() {
        int m = dpMask | (aimLocked ? VIRT_L2 : 0);
        for (int i = 0; i < ptrMasks.size(); i++) m |= ptrMasks.valueAt(i);
        curMask = m;
    }

    private void pushState() {
        int xbtns = curMask & 0xFFFF;
        int lt = (curMask & VIRT_L2) != 0 ? 255 : 0;
        int rt = (curMask & VIRT_R2) != 0 ? 255 : 0;
        int rx = Math.max(-32767, Math.min(32767, touchRx + gyroRx));
        int ry = Math.max(-32767, Math.min(32767, touchRy + gyroRy));
        GameActivity.nativeSetPadState(xbtns, curLx, curLy, rx, ry, lt, rt);
    }
}
