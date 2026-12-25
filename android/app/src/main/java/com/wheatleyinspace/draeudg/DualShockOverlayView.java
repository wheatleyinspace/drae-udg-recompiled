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

/**
 * DualShock 4 / XInput mobile touch + gyroscope overlay with built-in HUD layout editor.
 */
public class DualShockOverlayView extends View implements SensorEventListener {
    private static final String PREFS_NAME = "udg_touch_cfg";
    private static final int CFG_VERSION = 2;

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

    private static final int GYRO_OFF    = 0;
    private static final int GYRO_AIM    = 1;
    private static final int GYRO_ALWAYS = 2;

    private static final float DEADZONE_RIGHT_STICK = 9500.0f;
    private static final float GYRO_HAND_NOISE_RAD  = 0.045f;

    private static final class HudItem {
        final String id, title, label;
        final int kind, mask, color;
        final boolean isRect, allowCamDrag, canHide, defEnabled;
        final float defNx, defNy, baseR, baseW, baseH;

        float nx, ny, scale;
        boolean enabled;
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
    private HudItem stickItem, dpadItem;

    // Input state
    private float lsActiveCx, lsActiveCy, lsKnobX, lsKnobY;
    private int lsPointerId = -1;
    private int dpPointerId = -1, dpMask = 0;
    private int camPointerId = -1;
    private float camAnchorX, camAnchorY, camCurX, camCurY;
    private float camLastX, camLastY, camDownX, camDownY;
    private boolean camFromBtn = false, camDragActive = false;
    private boolean pcMouseCam = true;
    private float aimSensMult = 0.70f;
    private float camUnit = 10.0f;
    private float camSens = 1.2f;
    private float cachedDensity = 1.0f;
    private int cachedRotation = Surface.ROTATION_90;

    private final SparseIntArray ptrMasks = new SparseIntArray();
    private int curMask = 0, curLx = 0, curLy = 0;
    private int touchRx = 0, touchRy = 0, gyroRx = 0, gyroRy = 0;
    private boolean overlayVisible = true;

    // Smart AIM (L2): hold = release on lift; quick tap = lock ON until FIRE release or tap AIM again
    private boolean aimLocked = false, aimWasLockedAtDown = false, aimMoved = false;
    private int aimDownPid = -1;
    private long aimDownTime = 0;
    private float aimDownX = 0, aimDownY = 0;

    // Gyroscope
    private int gyroMode = GYRO_AIM;
    private float gyroSens = 1.0f;
    private long lastGyroTs = 0L;
    private final SensorManager sensorManager;
    private final Sensor gyroSensor;

    // HUD Editor UI
    private boolean editMode = false;
    private HudItem selectedItem = null;
    private int dragPointerId = -1;
    private float dragOffX, dragOffY;
    private LinearLayout editorBar = null, tabItemPane = null, tabCamPane = null;
    private int editorTab = 0; // 0 = button, 1 = camera & gyro
    private TextView txtSelName, txtSizeVal, txtSensVal, txtGyroVal;
    private SeekBar seekSize, seekSens, seekGyro;
    private Button btnHideItem, btnGyroMode, btnCamMode, btnAimMult, btnTabItem, btnTabCam;

    // Drawing tools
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
        gyroSensor = (sensorManager != null) ? sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE) : null;
    }

    private void initItems() {
        stickItem = new HudItem("ls", "L-Stick (Ходьба)", KIND_STICK, 0, "L", Color.LTGRAY,
                false, false, true, 0.14f, 0.75f, 11.2f, 0, 0, true);
        dpadItem  = new HudItem("dpad", "Крестовина (D-Pad)", KIND_DPAD, 0, "DPAD", Color.WHITE,
                false, false, true, 0.10f, 0.34f, 10.8f, 0, 0, true);
        items.add(stickItem);
        items.add(dpadItem);

        // Mobile TPS triggers & optional combo Aim+Fire button
        items.add(new HudItem("aim", "AIM (L2 Прицел)", KIND_BTN, VIRT_L2, "AIM", Color.rgb(90, 220, 255),
                false, true, true, 0.25f, 0.36f, 6.2f, 0, 0, true));
        items.add(new HudItem("fire", "FIRE (R2 Огонь)", KIND_BTN, VIRT_R2, "FIRE", Color.rgb(255, 165, 50),
                false, true, true, 0.74f, 0.54f, 6.8f, 0, 0, true));
        items.add(new HudItem("aim_fire", "AIM+FIRE (Прицел+Огонь)", KIND_BTN, VIRT_L2 | VIRT_R2, "A+F", Color.rgb(255, 110, 180),
                false, true, true, 0.74f, 0.35f, 6.2f, 0, 0, false));
        items.add(new HudItem("fire2", "FIRE #2 (Доп. огонь)", KIND_BTN, VIRT_R2, "FIRE", Color.rgb(255, 140, 40),
                false, true, true, 0.25f, 0.56f, 6.0f, 0, 0, false));

        // PS4 Face Buttons
        items.add(new HudItem("tri", "△ (Геноцид Джек)", KIND_BTN, BTN_Y, "△", Color.rgb(76, 217, 100),
                false, false, true, 0.86f, 0.60f, 5.8f, 0, 0, true));
        items.add(new HudItem("cir", "○ (Бег / Назад)", KIND_BTN, BTN_B, "○", Color.rgb(255, 69, 58),
                false, false, true, 0.93f, 0.72f, 5.8f, 0, 0, true));
        items.add(new HudItem("crs", "✕ (ОК)", KIND_BTN, BTN_A, "✕", Color.rgb(90, 170, 255),
                false, false, true, 0.86f, 0.84f, 5.8f, 0, 0, true));
        items.add(new HudItem("sqr", "□ (Правдопуля)", KIND_BTN, BTN_X, "□", Color.rgb(255, 105, 180),
                false, false, true, 0.79f, 0.72f, 5.8f, 0, 0, true));

        // Complete Top Shoulder & System Bar (L1, L2, L3, SHARE, PAD, CFG, OPTIONS, R3, R2, R1)
        items.add(new HudItem("l1", "L1", KIND_BTN, BTN_L1, "L1", Color.WHITE,
                true, false, true, 0.06f, 0.065f, 0, 8.5f, 5.4f, true));
        items.add(new HudItem("l2_top", "L2 (Верх)", KIND_BTN, VIRT_L2, "L2", Color.rgb(90, 220, 255),
                true, false, true, 0.15f, 0.065f, 0, 8.5f, 5.4f, true));
        items.add(new HudItem("l3", "L3", KIND_BTN, BTN_L3, "L3", Color.LTGRAY,
                true, false, true, 0.24f, 0.065f, 0, 7.8f, 5.4f, true));
        items.add(new HudItem("share", "SHARE", KIND_BTN, BTN_BACK, "SHARE", Color.LTGRAY,
                true, false, true, 0.33f, 0.065f, 0, 8.8f, 5.4f, true));
        items.add(new HudItem("pad", "PAD (Скрыть)", KIND_BTN, VIRT_TOGGLE, "PAD", Color.YELLOW,
                true, false, false, 0.43f, 0.065f, 0, 7.5f, 5.4f, true));
        items.add(new HudItem("cfg", "CFG (Настройка)", KIND_BTN, VIRT_CFG, "CFG", Color.rgb(120, 255, 170),
                true, false, false, 0.52f, 0.065f, 0, 7.5f, 5.4f, true));
        items.add(new HudItem("options", "OPTIONS (Скип/Меню)", KIND_BTN, BTN_START, "OPTIONS", Color.LTGRAY,
                true, false, true, 0.63f, 0.065f, 0, 11.2f, 5.4f, true));
        items.add(new HudItem("r3", "R3 (Сброс камеры)", KIND_BTN, BTN_R3, "R3", Color.LTGRAY,
                true, false, true, 0.75f, 0.065f, 0, 7.8f, 5.4f, true));
        items.add(new HudItem("r2_top", "R2 (Верх)", KIND_BTN, VIRT_R2, "R2", Color.rgb(255, 165, 50),
                true, false, true, 0.84f, 0.065f, 0, 8.5f, 5.4f, true));
        items.add(new HudItem("r1", "R1", KIND_BTN, BTN_R1, "R1", Color.WHITE,
                true, false, true, 0.93f, 0.065f, 0, 8.5f, 5.4f, true));
    }

    private void refreshDisplayMetricsAndRotation() {
        cachedDensity = Math.max(1.0f, getResources().getDisplayMetrics().density);
        WindowManager wm = (WindowManager) getContext().getSystemService(Context.WINDOW_SERVICE);
        if (wm != null && wm.getDefaultDisplay() != null) {
            cachedRotation = wm.getDefaultDisplay().getRotation();
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        refreshDisplayMetricsAndRotation();
        updateGyroListener();
    }

    @Override
    protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        if (sensorManager != null) sensorManager.unregisterListener(this);
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        refreshDisplayMetricsAndRotation();
        layoutAll();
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

    private void loadConfig() {
        SharedPreferences sp = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        if (sp.getInt("cfg_ver", 1) < CFG_VERSION) {
            camSens = 1.2f;
            pcMouseCam = true;
            aimSensMult = 0.70f;
            gyroMode = GYRO_AIM;
            gyroSens = 1.0f;
            for (HudItem it : items) it.reset();
            saveConfig();
        } else {
            camSens = Math.max(0.25f, Math.min(5.0f, sp.getFloat("cam_sens", 1.2f)));
            pcMouseCam = sp.getBoolean("pc_mouse_cam", true);
            aimSensMult = Math.max(0.30f, Math.min(1.50f, sp.getFloat("aim_sens_mult", 0.70f)));
            gyroMode = Math.max(0, Math.min(2, sp.getInt("gyro_mode", GYRO_AIM)));
            gyroSens = Math.max(0.25f, Math.min(3.0f, sp.getFloat("gyro_sens", 1.0f)));
            for (HudItem it : items) {
                it.nx = sp.getFloat("item_" + it.id + "_x", it.defNx);
                it.ny = sp.getFloat("item_" + it.id + "_y", it.defNy);
                it.scale = Math.max(0.5f, Math.min(2.0f, sp.getFloat("item_" + it.id + "_s", 1.0f)));
                it.enabled = !it.canHide || sp.getBoolean("item_" + it.id + "_e", it.defEnabled);
            }
        }
        GameActivity.nativeSetMouseCamEnabled(pcMouseCam);
        GameActivity.nativeSetCamBoost(Math.max(0.8f, camSens * 2.2f));
    }

    private void saveConfig() {
        SharedPreferences.Editor ed = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit();
        ed.putInt("cfg_ver", CFG_VERSION);
        ed.putFloat("cam_sens", camSens);
        ed.putBoolean("pc_mouse_cam", pcMouseCam);
        ed.putFloat("aim_sens_mult", aimSensMult);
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

    // ---- Gyroscope ----

    private void updateGyroListener() {
        if (sensorManager == null || gyroSensor == null) return;
        sensorManager.unregisterListener(this);
        lastGyroTs = 0L;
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
        if (gyroMode == GYRO_AIM && (curMask & VIRT_L2) == 0) {
            lastGyroTs = event.timestamp;
            if (gyroRx != 0 || gyroRy != 0) {
                gyroRx = 0;
                gyroRy = 0;
                pushState();
            }
            return;
        }

        int rot = cachedRotation;
        float vx = event.values[0], vy = event.values[1];
        float yaw = (rot == Surface.ROTATION_270) ? vx : -vx;
        float pitch = (rot == Surface.ROTATION_270) ? -vy : vy;

        if (pcMouseCam) {
            long ts = event.timestamp;
            float dt = (lastGyroTs > 0L) ? ((ts - lastGyroTs) * 1e-9f) : 0.0f;
            lastGyroTs = ts;
            if (dt <= 0.0f || dt > 0.1f) return;
            float mag = (float) Math.hypot(yaw, pitch);
            if (mag < GYRO_HAND_NOISE_RAD) return;
            float scale = 220.0f * gyroSens * ((curMask & VIRT_L2) != 0 ? aimSensMult : 1.0f);
            GameActivity.nativeAddMouseDelta(yaw * dt * scale, pitch * dt * scale);
            return;
        }

        float mag = (float) Math.hypot(yaw, pitch);
        if (mag < GYRO_HAND_NOISE_RAD) {
            if (gyroRx != 0 || gyroRy != 0) {
                gyroRx = 0;
                gyroRy = 0;
                pushState();
            }
            return;
        }

        float norm = Math.min(1.0f, (mag - GYRO_HAND_NOISE_RAD) / Math.max(0.2f, 2.0f / gyroSens));
        float outMag = DEADZONE_RIGHT_STICK + (32767.0f - DEADZONE_RIGHT_STICK) * norm;
        int nrx = clampStick(Math.round((yaw / mag) * outMag));
        int nry = clampStick(Math.round((-pitch / mag) * outMag));
        if (nrx != gyroRx || nry != gyroRy) {
            gyroRx = nrx;
            gyroRy = nry;
            pushState();
        }
    }

    // ---- HUD Editor ----

    private void enterEditMode() {
        editMode = true;
        clearActiveInput();
        if (selectedItem == null || !selectedItem.enabled) {
            for (HudItem it : items) {
                if (it.enabled) { selectedItem = it; break; }
            }
        }
        showEditorBar();
        invalidate();
    }

    private void exitEditMode(boolean save) {
        editMode = false;
        dragPointerId = -1;
        if (save) {
            saveConfig();
        } else {
            loadConfig();
            layoutAll();
            updateGyroListener();
        }
        hideEditorBar();
        invalidate();
    }

    private void switchEditorTab(int tab) {
        editorTab = tab;
        if (tabItemPane != null && tabCamPane != null) {
            tabItemPane.setVisibility(tab == 0 ? View.VISIBLE : View.GONE);
            tabCamPane.setVisibility(tab == 1 ? View.VISIBLE : View.GONE);
        }
        if (btnTabItem != null && btnTabCam != null) {
            stylePillBtn(btnTabItem, tab == 0 ? Color.argb(230, 58, 130, 246) : Color.argb(180, 44, 48, 60),
                    tab == 0 ? Color.WHITE : Color.LTGRAY);
            stylePillBtn(btnTabCam, tab == 1 ? Color.argb(230, 58, 130, 246) : Color.argb(180, 44, 48, 60),
                    tab == 1 ? Color.WHITE : Color.LTGRAY);
        }
    }

    private void stylePillBtn(Button b, int bgColor, int textColor) {
        float d = getContext().getResources().getDisplayMetrics().density;
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(bgColor);
        gd.setCornerRadius(14 * d);
        b.setBackground(gd);
        b.setTextColor(textColor);
    }

    private void showEditorBar() {
        if (editorBar != null) return;
        ViewGroup parent = (ViewGroup) getParent();
        if (parent == null) return;

        final Context ctx = getContext();
        float d = ctx.getResources().getDisplayMetrics().density;

        editorBar = new LinearLayout(ctx);
        editorBar.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (12 * d);
        editorBar.setPadding(pad, (int) (10 * d), pad, (int) (10 * d));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.argb(236, 18, 20, 26));
        bg.setCornerRadius(16 * d);
        bg.setStroke((int) (1.2f * d), Color.argb(120, 140, 180, 255));
        editorBar.setBackground(bg);

        // Top row: Tabs + Actions (Elements, Reset, Cancel, Save)
        LinearLayout topRow = new LinearLayout(ctx);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        btnTabItem = makeSmallBtn(ctx, "Кнопка", Color.WHITE, new OnClickListener() {
            @Override public void onClick(View v) { switchEditorTab(0); }
        });
        ((LinearLayout.LayoutParams) btnTabItem.getLayoutParams()).leftMargin = 0;
        topRow.addView(btnTabItem);

        btnTabCam = makeSmallBtn(ctx, "Камера и Гиро", Color.LTGRAY, new OnClickListener() {
            @Override public void onClick(View v) { switchEditorTab(1); }
        });
        topRow.addView(btnTabCam);

        View spacer = new View(ctx);
        topRow.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1.0f));

        topRow.addView(makeSmallBtn(ctx, "Элементы", Color.rgb(130, 205, 255), new OnClickListener() {
            @Override public void onClick(View v) { showToggleButtonsDialog(); }
        }));
        topRow.addView(makeSmallBtn(ctx, "Сброс", Color.rgb(255, 195, 110), new OnClickListener() {
            @Override public void onClick(View v) { confirmReset(); }
        }));
        topRow.addView(makeSmallBtn(ctx, "Отмена", Color.rgb(255, 130, 130), new OnClickListener() {
            @Override public void onClick(View v) { exitEditMode(false); }
        }));
        Button btnSave = makeSmallBtn(ctx, "Сохранить", Color.WHITE, new OnClickListener() {
            @Override public void onClick(View v) { exitEditMode(true); }
        });
        stylePillBtn(btnSave, Color.argb(230, 46, 168, 92), Color.WHITE);
        topRow.addView(btnSave);
        editorBar.addView(topRow);

        // Tab 0: Selected Button
        tabItemPane = new LinearLayout(ctx);
        tabItemPane.setOrientation(LinearLayout.VERTICAL);
        tabItemPane.setPadding(0, (int) (8 * d), 0, 0);

        LinearLayout itemInfoRow = new LinearLayout(ctx);
        itemInfoRow.setOrientation(LinearLayout.HORIZONTAL);
        itemInfoRow.setGravity(Gravity.CENTER_VERTICAL);

        txtSelName = new TextView(ctx);
        txtSelName.setTextColor(Color.rgb(255, 225, 115));
        txtSelName.setTextSize(13);
        itemInfoRow.addView(txtSelName, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

        txtSizeVal = new TextView(ctx);
        txtSizeVal.setTextColor(Color.WHITE);
        txtSizeVal.setTextSize(13);
        txtSizeVal.setPadding(0, 0, (int) (10 * d), 0);
        itemInfoRow.addView(txtSizeVal);

        btnHideItem = makeSmallBtn(ctx, "Скрыть", Color.rgb(255, 115, 105), new OnClickListener() {
            @Override public void onClick(View v) {
                if (selectedItem != null && selectedItem.canHide) confirmHideItem(selectedItem);
            }
        });
        itemInfoRow.addView(btnHideItem);
        tabItemPane.addView(itemInfoRow);

        seekSize = new SeekBar(ctx);
        seekSize.setMax(150);
        seekSize.setPadding((int) (6 * d), (int) (6 * d), (int) (6 * d), (int) (2 * d));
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
        tabItemPane.addView(seekSize, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        editorBar.addView(tabItemPane);

        // Tab 1: Camera & Gyro
        tabCamPane = new LinearLayout(ctx);
        tabCamPane.setOrientation(LinearLayout.VERTICAL);
        tabCamPane.setPadding(0, (int) (8 * d), 0, 0);

        LinearLayout modeRow = new LinearLayout(ctx);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);
        modeRow.setGravity(Gravity.CENTER_VERTICAL);

        btnCamMode = makeSmallBtn(ctx, "Кам: ПК-Мышь", Color.rgb(255, 210, 120), new OnClickListener() {
            @Override public void onClick(View v) {
                pcMouseCam = !pcMouseCam;
                touchRx = 0; touchRy = 0;
                gyroRx = 0; gyroRy = 0;
                GameActivity.nativeSetMouseCamEnabled(pcMouseCam);
                pushState();
                updateEditorLabels();
            }
        });
        ((LinearLayout.LayoutParams) btnCamMode.getLayoutParams()).leftMargin = 0;
        modeRow.addView(btnCamMode);

        btnAimMult = makeSmallBtn(ctx, "Прицел: 70%", Color.rgb(120, 220, 255), new OnClickListener() {
            @Override public void onClick(View v) {
                if (aimSensMult < 0.60f) aimSensMult = 0.70f;
                else if (aimSensMult < 0.85f) aimSensMult = 1.00f;
                else aimSensMult = 0.50f;
                updateEditorLabels();
            }
        });
        modeRow.addView(btnAimMult);

        btnGyroMode = makeSmallBtn(ctx, "Гиро: Прицел", Color.rgb(150, 255, 220), new OnClickListener() {
            @Override public void onClick(View v) {
                gyroMode = (gyroMode + 1) % 3;
                updateGyroListener();
                updateEditorLabels();
            }
        });
        modeRow.addView(btnGyroMode);
        tabCamPane.addView(modeRow);

        // Camera sensitivity slider (full width)
        LinearLayout sensRow = new LinearLayout(ctx);
        sensRow.setOrientation(LinearLayout.HORIZONTAL);
        sensRow.setGravity(Gravity.CENTER_VERTICAL);
        sensRow.setPadding(0, (int) (6 * d), 0, 0);

        txtSensVal = new TextView(ctx);
        txtSensVal.setTextColor(Color.rgb(90, 220, 255));
        txtSensVal.setTextSize(12);
        sensRow.addView(txtSensVal, new LinearLayout.LayoutParams((int) (115 * d), ViewGroup.LayoutParams.WRAP_CONTENT));

        seekSens = new SeekBar(ctx);
        seekSens.setMax(475);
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
        sensRow.addView(seekSens, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));
        tabCamPane.addView(sensRow);

        // Gyro sensitivity slider (full width)
        LinearLayout gyroRow = new LinearLayout(ctx);
        gyroRow.setOrientation(LinearLayout.HORIZONTAL);
        gyroRow.setGravity(Gravity.CENTER_VERTICAL);
        gyroRow.setPadding(0, (int) (4 * d), 0, 0);

        txtGyroVal = new TextView(ctx);
        txtGyroVal.setTextColor(Color.rgb(150, 255, 220));
        txtGyroVal.setTextSize(12);
        gyroRow.addView(txtGyroVal, new LinearLayout.LayoutParams((int) (115 * d), ViewGroup.LayoutParams.WRAP_CONTENT));

        seekGyro = new SeekBar(ctx);
        seekGyro.setMax(275);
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
        gyroRow.addView(seekGyro, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));
        tabCamPane.addView(gyroRow);

        editorBar.addView(tabCamPane);

        int barW = Math.min((int) (460 * d), Math.max(getWidth() - (int) (24 * d), (int) (280 * d)));
        RelativeLayout.LayoutParams lp = new RelativeLayout.LayoutParams(
                barW, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.addRule(RelativeLayout.ALIGN_PARENT_BOTTOM, RelativeLayout.TRUE);
        lp.addRule(RelativeLayout.CENTER_HORIZONTAL, RelativeLayout.TRUE);
        lp.bottomMargin = (int) (10 * d);
        parent.addView(editorBar, lp);
        switchEditorTab(0);
        updateEditorLabels();
    }

    private void confirmHideItem(final HudItem item) {
        new AlertDialog.Builder(getContext(), android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Скрыть кнопку?")
            .setMessage("Убрать «" + item.title + "» с экрана? Её всегда можно вернуть через кнопку «Элементы».")
            .setPositiveButton("Скрыть", new DialogInterface.OnClickListener() {
                @Override public void onClick(DialogInterface dlg, int w) {
                    item.enabled = false;
                    selectedItem = null;
                    for (HudItem it : items) {
                        if (it.enabled) { selectedItem = it; break; }
                    }
                    updateEditorLabels();
                    invalidate();
                }
            })
            .setNegativeButton("Отмена", null)
            .show();
    }

    private void confirmReset() {
        new AlertDialog.Builder(getContext(), android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Сбросить настройки?")
            .setMessage("Вернуть расположение, размер кнопок и чувствительность камеры по умолчанию?")
            .setPositiveButton("Сбросить", new DialogInterface.OnClickListener() {
                @Override public void onClick(DialogInterface dlg, int w) {
                    camSens = 1.2f;
                    pcMouseCam = true;
                    aimSensMult = 0.70f;
                    gyroMode = GYRO_AIM;
                    gyroSens = 1.0f;
                    GameActivity.nativeSetMouseCamEnabled(true);
                    GameActivity.nativeSetCamBoost(Math.max(0.8f, camSens * 2.2f));
                    for (HudItem it : items) it.reset();
                    layoutAll();
                    updateGyroListener();
                    updateEditorLabels();
                    invalidate();
                }
            })
            .setNegativeButton("Отмена", null)
            .show();
    }

    private Button makeSmallBtn(Context ctx, String text, int textColor, OnClickListener l) {
        float d = ctx.getResources().getDisplayMetrics().density;
        Button b = new Button(ctx);
        b.setText(text);
        b.setTextSize(12);
        b.setAllCaps(false);
        b.setPadding((int) (10 * d), (int) (4 * d), (int) (10 * d), (int) (4 * d));
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        stylePillBtn(b, Color.argb(190, 44, 48, 60), textColor);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = (int) (6 * d);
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
        txtSensVal.setText("Камера: " + spct + "%");
        seekSens.setProgress(Math.max(0, Math.min(475, spct - 25)));

        btnCamMode.setText(pcMouseCam ? "Кам: ПК-Мышь" : "Кам: Стик");
        btnAimMult.setText("Прицел: " + Math.round(aimSensMult * 100) + "%");
        String gLabel = gyroMode == GYRO_OFF ? "Гиро: Выкл" : (gyroMode == GYRO_AIM ? "Гиро: Прицел" : "Гиро: Всегда");
        btnGyroMode.setText(gLabel);
        int gpct = Math.round(gyroSens * 100);
        txtGyroVal.setText("Гиро: " + gpct + "%");
        seekGyro.setEnabled(gyroMode != GYRO_OFF);
        seekGyro.setProgress(Math.max(0, Math.min(275, gpct - 25)));
    }

    private void showToggleButtonsDialog() {
        final List<HudItem> hideable = new ArrayList<>();
        for (HudItem it : items) {
            if (it.canHide) hideable.add(it);
        }
        String[] names = new String[hideable.size()];
        boolean[] checked = new boolean[hideable.size()];
        for (int i = 0; i < hideable.size(); i++) {
            names[i] = hideable.get(i).title;
            checked[i] = hideable.get(i).enabled;
        }
        new AlertDialog.Builder(getContext(), android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Элементы управления")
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

    // ---- Rendering ----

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

        for (HudItem it : items) {
            if (!it.enabled) continue;
            if (it.kind == KIND_STICK) {
                drawStick(canvas, lsActiveCx, lsActiveCy, it.r, lsKnobX, lsKnobY, u);
            } else if (it.kind == KIND_DPAD) {
                drawDpadDisc(canvas, it, u);
            } else {
                boolean pressed = (curMask & it.mask) == it.mask && it.mask != 0;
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
                        textPaint.setTextSize(u * 2.5f * it.scale);
                        canvas.drawText(it.label, it.cx, it.cy + u * 0.85f * it.scale, textPaint);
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

        if (camPointerId != -1 && !editMode && !pcMouseCam) {
            drawStick(canvas, camAnchorX, camAnchorY, getCamMaxR(), camCurX, camCurY, u);
        }
    }

    // ---- Touch Handling ----

    private float getCamMaxR() {
        return Math.max(camUnit * 2.5f, Math.min(camUnit * 22.0f, (camUnit * 9.5f) / camSens));
    }

    private static int clampStick(int v) {
        return Math.max(-32767, Math.min(32767, v));
    }

    private void updateLeftStick(float x, float y) {
        float r = stickItem.r;
        float dx = x - lsActiveCx, dy = y - lsActiveCy;
        float dist = (float) Math.hypot(dx, dy);
        if (dist > r && dist > 0.001f) {
            dx = dx * r / dist;
            dy = dy * r / dist;
        }
        curLx = clampStick(Math.round((dx / r) * 32767.0f));
        curLy = clampStick(Math.round((-dy / r) * 32767.0f));
        lsKnobX = lsActiveCx + dx;
        lsKnobY = lsActiveCy + dy;
    }

    private int computeDpadMask(float x, float y) {
        float dx = x - dpadItem.cx, dy = y - dpadItem.cy;
        if (Math.hypot(dx, dy) < dpadItem.r * 0.20f) return 0;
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
        float dx = x - camAnchorX, dy = y - camAnchorY;
        float dist = (float) Math.hypot(dx, dy);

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

        float norm = Math.min(1.0f, (dist - rest) / Math.max(1.0f, maxR - rest));
        float outMag = DEADZONE_RIGHT_STICK + (32767.0f - DEADZONE_RIGHT_STICK) * norm;
        touchRx = clampStick(Math.round((dx / dist) * outMag));
        touchRy = clampStick(Math.round((-dy / dist) * outMag));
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

    private boolean handleEditTouch(MotionEvent ev) {
        int action = ev.getActionMasked();
        int idx = ev.getActionIndex();
        int pid = ev.getPointerId(idx);

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            float x = ev.getX(idx), y = ev.getY(idx);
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
                switchEditorTab(0);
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
            if (pid == dragPointerId || action == MotionEvent.ACTION_CANCEL) dragPointerId = -1;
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

            int hitMask = 0;
            boolean startsCamDrag = false;
            for (HudItem b : items) {
                if (b.kind == KIND_BTN && b.hit(x, y, 1.15f)) {
                    hitMask |= b.mask;
                    if (b.allowCamDrag) startsCamDrag = true;
                }
            }
            if (hitMask != 0) {
                if ((hitMask & VIRT_CFG) != 0) { enterEditMode(); return true; }
                if ((hitMask & VIRT_TOGGLE) != 0) { clearActiveInput(); overlayVisible = false; invalidate(); return true; }

                ptrMasks.put(pid, hitMask);
                if ((hitMask & VIRT_L2) != 0 && (hitMask & VIRT_R2) == 0 && aimDownPid == -1) {
                    aimDownPid = pid;
                    aimDownTime = SystemClock.uptimeMillis();
                    aimDownX = x;
                    aimDownY = y;
                    aimMoved = false;
                    aimWasLockedAtDown = aimLocked;
                }
                if (startsCamDrag && x >= getWidth() * 0.44f && camPointerId == -1) {
                    camPointerId = pid;
                    camFromBtn = true;
                    camDragActive = false;
                    camDownX = x;
                    camDownY = y;
                    camAnchorX = x;
                    camAnchorY = y;
                    camCurX = x;
                    camCurY = y;
                    camLastX = x;
                    camLastY = y;
                }
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }

            if (dpPointerId == -1 && dpadItem.hit(x, y, 1.15f)) {
                dpPointerId = pid;
                dpMask = computeDpadMask(x, y);
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }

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

            if (x >= getWidth() * 0.44f && (camPointerId == -1 || camFromBtn)) {
                camPointerId = pid;
                camFromBtn = false;
                camDragActive = true;
                camDownX = x;
                camDownY = y;
                camAnchorX = x;
                camAnchorY = y;
                camCurX = x;
                camCurY = y;
                camLastX = x;
                camLastY = y;
                invalidate();
                return true;
            }
            return false;
        }

        if (action == MotionEvent.ACTION_MOVE) {
            boolean changed = false;
            boolean handled = false;
            for (int i = 0; i < ev.getPointerCount(); i++) {
                int p = ev.getPointerId(i);
                float x = ev.getX(i), y = ev.getY(i);
                if (p == lsPointerId) {
                    updateLeftStick(x, y);
                    changed = true;
                } else if (p == dpPointerId) {
                    int nm = computeDpadMask(x, y);
                    if (nm != dpMask) { dpMask = nm; changed = true; }
                }
                if (p == aimDownPid && Math.hypot(x - aimDownX, y - aimDownY) > camUnit * 1.2f) {
                    aimMoved = true;
                }
                if (p == camPointerId) {
                    if (pcMouseCam) {
                        if (!camDragActive) {
                            float slop = 3.0f * cachedDensity;
                            if (Math.hypot(x - camDownX, y - camDownY) >= slop) {
                                camDragActive = true;
                                camLastX = x;
                                camLastY = y;
                            }
                        } else {
                            float dx = x - camLastX;
                            float dy = y - camLastY;
                            camLastX = x;
                            camLastY = y;
                            float d = cachedDensity;
                            float aimM = ((curMask & VIRT_L2) != 0) ? aimSensMult : 1.0f;
                            float scale = (1.15f * camSens * aimM) * (2.5f / d);
                            GameActivity.nativeAddMouseDelta(dx * scale, dy * scale);
                        }
                        handled = true;
                    } else {
                        updateCameraStick(x, y);
                        changed = true;
                    }
                }
                if (ptrMasks.indexOfKey(p) >= 0 && p != camPointerId) {
                    int hitMask = 0;
                    for (HudItem b : items) {
                        if (b.kind == KIND_BTN && b.mask != VIRT_TOGGLE && b.mask != VIRT_CFG && b.hit(x, y, 1.15f)) {
                            hitMask |= b.mask;
                        }
                    }
                    if (hitMask != ptrMasks.get(p)) {
                        ptrMasks.put(p, hitMask);
                        changed = true;
                    }
                }
            }
            if (changed) {
                recomputeMask();
                pushState();
                invalidate();
                return true;
            }
            return handled;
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
                    camFromBtn = false;
                    camDragActive = false;
                    touchRx = 0; touchRy = 0;
                    handled = true;
                }
                if (pid == aimDownPid) {
                    long heldMs = SystemClock.uptimeMillis() - aimDownTime;
                    aimLocked = (heldMs < 240 && !aimMoved) && !aimWasLockedAtDown;
                    aimDownPid = -1;
                    handled = true;
                }
                if (ptrMasks.indexOfKey(pid) >= 0) {
                    int releasedMask = ptrMasks.get(pid);
                    ptrMasks.delete(pid);
                    if ((releasedMask & VIRT_R2) != 0) aimLocked = false;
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
        int rx = clampStick(touchRx + gyroRx);
        int ry = clampStick(touchRy + gyroRy);
        GameActivity.nativeSetPadState(xbtns, curLx, curLy, rx, ry, lt, rt);
    }
}
