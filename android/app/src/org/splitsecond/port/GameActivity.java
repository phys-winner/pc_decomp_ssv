package org.splitsecond.port;

import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.provider.Settings;
import android.view.Display;
import android.view.InputDevice;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;
import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Locale;
import org.splitsecond.port.launcher.Launch;
import org.splitsecond.port.launcher.FpsOverlay;
import org.splitsecond.port.launcher.WorkshopStore;

public final class GameActivity extends Activity implements SurfaceHolder.Callback, View.OnTouchListener {
    static { System.loadLibrary("splitsecond"); }
    // The native mod snapshot survives Activity recreation.
    private static boolean workshopPrepared;
    static native void nativeSurface(Surface surface);
    static native int nativeStart(String game, String images, String userdata, android.content.res.AssetManager assets, boolean crashTest, int renderScale);
    static native int nativeStatus();
    /** "start\n<reason>" or "lost\n<reason>" once the selected renderer failed (cdr_renderer_failure.c), else null. */
    static native String nativeRendererFailure();
    static native void nativeHudEnabled(boolean enabled);
    static native long nativeFrameTimes(int[] intervalsUs);
    static native String nativeGpuStrings();
    static native float nativeGameFpsLimit();
    static native void nativePause(boolean paused);
    static native void nativeBackground();
    static native void nativeClose(boolean immediate);
    void refreshOnlineOptions() { if (pages != null) pages.push(); }
    static native int nativeOnlineNotice();
    static native void nativeOnline(boolean enabled, String server, String name, String relay, String privateDir);
    static native void nativeSlowMotion60(boolean enabled);
    static native void nativeCheats(boolean power, int speed, boolean rivals, boolean unlock);

    void applyCheats() {
        nativeCheats("1".equals(org.splitsecond.port.launcher.PortOptions.value(this, "power_cheat")),
            Integer.parseInt(org.splitsecond.port.launcher.PortOptions.value(this, "game_speed")),
            "1".equals(org.splitsecond.port.launcher.PortOptions.value(this, "ai_full_power_bar")),
            "1".equals(org.splitsecond.port.launcher.PortOptions.value(this, "unlock_all_content")));
    }
    static native boolean nativeSession();
    private static native boolean nativeLan();
    static native void nativeKey(int vk, boolean down);
    static native void nativeText(String text);
    static native void nativeDelete();
    static native void nativeButton(boolean down);
    static native void nativeRightButton(boolean down);
    static native void nativeMouseButton(int button, boolean down);
    static native boolean nativeProfileHit(float x, float y);
    static native void nativePlayerName(byte[] utf8);
    static native byte[] nativePlayerNameGet();
    static native void nativeWheel(int delta);
    static native boolean nativeMenuScroll(int steps);
    static native void nativeUiScale(int percent);
    static native void nativeLanguage(String language);
    static native boolean nativeRaceMenuSelect(float x, float y);
    static native float[] nativeSettingsEntry();
    static native void nativeSettingsCaption(String text);
    static native void nativeAspectCorrection(boolean enabled);
    static native void nativeInstantSteering(boolean enabled);
    static native void nativeSteeringDigital(boolean digital);
    static native int nativeRumble(boolean clear);
    static native int nativeRumbleSecond();
    static native void nativeUpscaler(int mode);
    static native int nativeUpscalerStatus();
    static native int nativeMenuControl(float x, float y);
    static native boolean nativeMenuOption(int direction);
    /** Picture of the views above the game for the renderer to draw (GameRoot); null = none. False: this renderer cannot. */
    static native boolean nativeOverlayImage(android.graphics.Bitmap image, int fadeMs);
    /** The latest picture is in a presented frame. */
    static native boolean nativeOverlayShown();
    static native boolean nativePointer(float x, float y, boolean relative);
    static native int nativeConfigure(float fps);
    static native void nativeDisplayRates(float[] rates, float selected);
    static native int nativeRefreshRequest();
    static native boolean nativeLauncherClick();
    static native void nativeDrive(float steer, float throttle, float brake);
    static native void nativeHorizon(float degrees);
    /** Turn of the race camera against the phone, clockwise in degrees (host/ss_camera.c). */
    static native void nativeCameraRoll(float degrees);
    static native void nativeDriving(boolean active);
    static native void nativeGamepad(int mask, boolean down);
    static native void nativeController(int buttons, float leftX, float leftY, float rightX, float rightY,
        float leftTrigger, float rightTrigger);
    static native void nativeTouchMode(boolean touch);
    static native int nativeUiScene();
    static native int nativeTouchScene();
    /** Bits: 1 race, 2 start countdown, 4 / 8 a power play of level 1 / 2 would start; the number of the race above bit 7.
     *  icons: count, then for each of the game's own icons levels, centre x and y, half width and height (0..1). */
    static native int nativeRaceState(float[] icons);
    static native void nativeFieldOfView(int percent);
    static native void nativePictureOption(int index, int value);
    static final String[] PICTURE_KEYS = { "motion_blur", "vignette", "screen_gradient", "lens_flare", "explosion_shake", "deband", "anisotropy", "aa", "sharpen", "shadow_softness", "shadow_distance", "opponent_cars" };
    void applyPictureOption(String key) {
        for (int i = 0; i < PICTURE_KEYS.length; ++i) if (PICTURE_KEYS[i].equals(key))
            nativePictureOption(i, Integer.parseInt(org.splitsecond.port.launcher.PortOptions.value(this, key)));
    }
    private void pictureEnvironment() {
        for (String key : PICTURE_KEYS) try {
            android.system.Os.setenv("SS_BOA_" + key.toUpperCase(Locale.ROOT), ("deband".equals(key) ? "1" : org.splitsecond.port.launcher.PortOptions.value(this, key)), true);
        } catch (android.system.ErrnoException e) { throw new IllegalStateException(e); }
    }
    static native void nativeRenderScale(int percent);
    static native boolean nativeRaceCountdown();
    static native void nativeTouchHud(boolean active);
    static native void nativeWeaponHud(int mask, float[] anchors);
    static native int nativeHudHit(float x, float y);
    static native int nativeRaceWeapons();
    static native int nativeReplayState();
    static native boolean nativeReplaySelect(int item);
    static native int nativeReplayPoint(float x, float y);
    static native boolean nativeEditorTransform(float dx, float dy, float scale, float x, float y);
    static native boolean nativeTextEditorWanted();
    static native long nativeUiFrame();
    static native void nativeTextEditorClose();
    /** host/ss_ui_touch.c: one finger on the game's own screens; action 0 down, 1 move, 2 up, 3 cancel, 4 back; x, y 0..1. */
    static native void nativeUiTouch(int action, float x, float y, int milliseconds);
    static native void nativeUiTouchSize(float widthMm, float heightMm);
    /** Bit 0: the first menu has been reached; bit 1: a menu takes input now; bit 2: the controls screen waits for a key;
     *  bit 3: the drive before the start runs, a tap shortens it; bit 4: the tapped field is a password;
     *  the rest counts taps on a text field. */
    static native int nativeUiState();
    static native void nativeUiPages(String[] table);
    static native int nativeUiPageEvent();
    static native String nativeUiText();
    static native void nativeUiTextSet(String text, boolean accept);

    private final Handler handler = new Handler();
    private GameRoot root;
    private SurfaceView surface;
    private TextView status, continueButton;
    private LoadingCover cover;
    private long coverSince;
    private int fieldTaps;
    DrivingControls drivingControls;
    private TouchMenuController touchMenu;
    private Launch launch;
    private Object backCallback;
    private SharedPreferences preferences;
    private boolean parallelThreads = true;
    private int nextFpsLimit = DEFAULT_FPS;
    private boolean qaPreferences;
    private FpsOverlay fpsOverlay;
    private static android.content.Context lanContext;
    private static android.net.wifi.WifiManager.MulticastLock lanLock;
    private static android.net.wifi.WifiManager.WifiLock lanWifiLock;
    private boolean surfaceReady, started, launcherVisible, gameReady, activityResumed;
    private int mouseButtons;
    private boolean hardwareInput, profileClick;
    private android.app.AlertDialog nameDialog;
    private android.app.AlertDialog inputDialog;
    private android.app.AlertDialog qualityDialog;
    private boolean inputPrompted, externalInputAttached;
    private final GamepadInput gamepad = new GamepadInput(0x10000), secondPad = new GamepadInput(0x20000);
    private boolean splitScreen;
    private int firstId, secondId, keyboardId = Integer.MIN_VALUE;
    private GameVibration vibration;
    OptionActions optionActions;
    private GamePages pages;
    void pagesChanged() { pages.push(); }
    private final Runnable vibrationPoll = new Runnable() {
        @Override public void run() {
            if (!activityResumed) return;
            // TODO(P6) rebind: retained Crashday native action mapping.
            int motors = gameReady ? nativeRumble(false) : 0, state = splitPads();
            vibration.update(motors, splitScreen ? nativeRumbleSecond() : motors, (state & (DrivingControls.RACE_TWO_PADS |
                DrivingControls.RACE_PAD_LATE)) == DrivingControls.RACE_TWO_PADS ? secondPad.deviceId() : gamepad.deviceId(),
                controllerVibration, deviceVibration);
            if (gameReady) { pages.poll(); drivingControls.pollRace(); }
            handler.postDelayed(this, 33);
        }
    };
    private final android.hardware.input.InputManager.InputDeviceListener deviceListener =
        new android.hardware.input.InputManager.InputDeviceListener() {
            @Override public void onInputDeviceAdded(int id) { inputDevicesChanged(); }
            @Override public void onInputDeviceChanged(int id) { gamepad.removed(id); secondPad.removed(id); inputDevicesChanged(); }
            @Override public void onInputDeviceRemoved(int id) {
                if (splitScreen) android.util.Log.i("SplitSecond", "[split] input device " + id + " gone, first pad " + firstId + ", second " + secondId);
                // In the split screen only what that device gave is let go: the other player drives on.
                if (!splitScreen && id == gamepad.deviceId()) gamepad.gone();
                if (!splitScreen || id == keyboardId) cancelInput();
                if (splitScreen && (id == firstId || id == gamepad.deviceId())) gamepad.gone();
                if (splitScreen && id == secondId) secondPad.gone();
                inputDevicesChanged();
            }
        };

    /** The state of the race; notices when the split screen begins or ends. */
    private int splitPads() {
        int state = gameReady ? nativeRaceState(null) : 0;
        boolean split = (state & DrivingControls.RACE_SPLIT) != 0;
        if (split != splitScreen) {
            splitScreen = split;
            firstId = gamepad.deviceId();
            secondId = Integer.MIN_VALUE;
            secondPad.release();
        }
        return state;
    }

    /** The game has one pad, the one used last. Only in the split screen a second one joins with a button, and both keep
     *  their places as long as they are connected; the host knows which player gets which. Null: a third pad. */
    private GamepadInput pad(int id, boolean button) {
        splitPads();
        if (!splitScreen) return gamepad;
        if (id == secondId) return secondPad;
        if (id == firstId) return gamepad;
        if (InputDevice.getDevice(firstId) == null) {
            if (button) firstId = id;
            return gamepad;
        }
        if (!button || InputDevice.getDevice(secondId) != null) return null;
        secondId = id;
        return secondPad;
    }
    int aspectMode;
    int controlLayout, immersiveSteering, brakeHelp;
    boolean levelHorizon = true;
    int steeringMode, steeringSensitivity, turnSensitivity = 10, uiScale = 100, renderScale = 100;
    boolean instantSteering, aspectCorrection, controllerVibration, deviceVibration;
    int upscaler;
    /* Owner 2026-12-24: Medium unless the player picks another one; -1 = the game's own choice. */
    private static final int DEFAULT_GRAPHICS_QUALITY = 1;
    int graphicsQuality = DEFAULT_GRAPHICS_QUALITY;
    private int runningUpscaler;
    String language;
    private String runningLanguage;
    private static final String[] LANGUAGES = GameLanguage.VALUES;
    float fpsLimit;
    boolean fpsConfiguredByLauncher;
    private float displayRate;
    private boolean requestDisplay60 = true;
    private boolean displayModeLogged;
    private boolean touchEditor, startTaken;
    private float[] fpsRates = new float[0];
    private TextInputView textInput;
    private boolean textEditorActive, imeVisible, fpsQaOverride;
    private int textGeneration;

    private final Runnable progress = new Runnable() {
        @Override public void run() {
            if (!started) return;
            /* The selected renderer did not start or lost its GPU device (android/host/cdr_renderer_failure.c, the
               launcher's renderer failure policy): the game stops, the launcher offers the next renderer. */
            // TODO(P6) rebind: retained Crashday native action mapping.
            String failure = nativeRendererFailure();
            if (failure != null) {
                int split = failure.indexOf('\n');
                launch.rendererFailed(split >= 0 ? failure.substring(split + 1) : failure, failure.startsWith("lost"));
                return;
            }
            pollRefreshRate();
            // TODO(P6) rebind: retained Crashday native action mapping.
            int result = nativeStatus();
            if (result == Integer.MAX_VALUE - 1) {
                launcherVisible = true;
                // TODO(P6) rebind: retained Crashday native action mapping.
                if (nativeLauncherClick()) {
                    launcherVisible = false;
                    status.setVisibility(View.GONE);
                } else {
                    handler.postDelayed(this, 100);
                    return;
                }
            } else if (result == Integer.MAX_VALUE) {
                launcherVisible = false;
                gameReady = true;
                status.setVisibility(View.GONE);
                uncover();
                syncMenu();
                launch.firstFrame(root);
                if (cover == null) offerTouchVisibility();
            } else if (result != Integer.MIN_VALUE) {
                gameReady = false;
                // TODO(P6) rebind: retained Crashday native action mapping.
                vibration.stop(); nativeRumble(true);
                if (result == 0) {
                    launch.exited(0);
                    return;
                }
                removeCover();
                status.setText("Игра остановилась: код " + result + ". Журнал: userdata/splitsecond.log");
                status.setVisibility(View.VISIBLE);
                return;
            }
            handler.postDelayed(this, 100);
        }
    };

    private void immersive() {
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN |
            View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY |
            View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN |
            View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        if (Build.VERSION.SDK_INT >= 30) {
            android.view.WindowInsetsController controller = getWindow().getInsetsController();
            if (controller != null) {
                controller.hide(android.view.WindowInsets.Type.systemBars());
                controller.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        }
    }

    float pointerX(float x) { return x / Math.max(1, getWidth()); }
    float pointerY(float y) { return y / Math.max(1, getHeight()); }

    private void cancelWindowInput() {
        // A completed tap or a swipe can still be queued after the pointer is gone.
        if (touchMenu != null) nativeUiTouch(6, 0, 0, 0); // EV_WINDOW_LOST
        cancelInput();
    }

    private void cancelInput() {
        if (drivingControls != null) drivingControls.release();
        if (touchMenu != null) touchMenu.cancelGesture();
        mouseButtons = 0;
        profileClick = false;
        gamepad.release();
        secondPad.release();
        if (vibration != null) vibration.stop();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeRumble(true);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeCancelInput();
    }

    private void applySafeInsets(android.view.WindowInsets insets) {
        int left, top, right, bottom;
        boolean shown;
        if (Build.VERSION.SDK_INT >= 30) {
            android.graphics.Insets safe = insets.getInsets(
                android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout());
            left = safe.left; top = safe.top; right = safe.right; bottom = safe.bottom;
            shown = insets.isVisible(android.view.WindowInsets.Type.ime());
        } else {
            left = insets.getSystemWindowInsetLeft(); top = insets.getSystemWindowInsetTop();
            right = insets.getSystemWindowInsetRight(); bottom = insets.getSystemWindowInsetBottom();
            shown = bottom > insets.getStableInsetBottom() + Math.round(100 * getResources().getDisplayMetrics().density);
            if (shown) bottom = insets.getStableInsetBottom();
            if (Build.VERSION.SDK_INT >= 28) {
                android.view.DisplayCutout cutout = insets.getDisplayCutout();
                if (cutout != null) {
                    left = Math.max(left, cutout.getSafeInsetLeft()); top = Math.max(top, cutout.getSafeInsetTop());
                    right = Math.max(right, cutout.getSafeInsetRight()); bottom = Math.max(bottom, cutout.getSafeInsetBottom());
                }
            }
        }
        if (shown) imeVisible = true;
        else if (imeVisible) {
            imeVisible = false;
            if (textEditorActive) closeTextEditor();
        }
        cancelInput();
        drivingControls.setSafeInsets(left, top, right, bottom);
        android.util.DisplayMetrics screen = getResources().getDisplayMetrics();
        nativeUiTouchSize(getWidth() / screen.xdpi * 25.4f, getHeight() / screen.ydpi * 25.4f);
        FrameLayout.LayoutParams next = (FrameLayout.LayoutParams) continueButton.getLayoutParams();
        next.setMargins(0, 0, right + Math.round(12 * getResources().getDisplayMetrics().density), bottom);
        continueButton.setLayoutParams(next);
        FrameLayout.LayoutParams message = (FrameLayout.LayoutParams) status.getLayoutParams();
        message.setMargins(left, 0, right, bottom);
        status.setLayoutParams(message);
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) {
            immersive();
            if (root != null) root.requestApplyInsets();
        } else {
            cancelWindowInput();
        }
    }

    private void refreshFpsRates() {
        Display display = getWindowManager().getDefaultDisplay();
        Display.Mode current = display.getMode();
        ArrayList<Float> values = new ArrayList<>();
        for (Display.Mode mode : display.getSupportedModes()) {
            float rate = mode.getRefreshRate();
            if (mode.getPhysicalWidth() == current.getPhysicalWidth() && mode.getPhysicalHeight() == current.getPhysicalHeight() &&
                rate > 0 && !values.contains(rate)) values.add(rate);
        }
        Collections.sort(values);
        fpsRates = new float[values.size()];
        for (int i = 0; i < values.size(); ++i) fpsRates[i] = values.get(i);
    }

    private boolean containsFps(float rate) {
        for (float candidate : fpsRates) if (Math.abs(candidate - rate) < .01f) return true;
        return false;
    }

    /** The frame limit of a player who never chose one (also "default" in port.json and selected_fps in android_main.c). */
    static final int DEFAULT_FPS = 60;

    /** Only the limits offered in the port settings are accepted. */
    static float allowedFps(float value) {
        int rounded = Math.round(value);
        if (Math.abs(value - rounded) < .01f && Fps120.allowed(rounded)) return rounded;
        return DEFAULT_FPS;
    }

    static float parseFps(String option) {
        try { return option == null ? DEFAULT_FPS : allowedFps(Float.parseFloat(option.trim())); }
        catch (NumberFormatException e) { return DEFAULT_FPS; }
    }

    private float fpsValue() {
        return allowedFps(fpsLimit);
    }

    private void applyFps() {
        refreshFpsRates();
        fpsLimit = Fps120.effective(this, fpsValue());
        WindowManager.LayoutParams options = getWindow().getAttributes();
        Display display = getWindowManager().getDefaultDisplay();
        Display.Mode current = display.getMode();
        Display.Mode chosen = null, highest = null;
        if (fpsValue() > 60f) {
            chosen = Fps120.mode(display, fpsValue());
        } else if (requestDisplay60) {
            for (Display.Mode mode : display.getSupportedModes()) {
                if (mode.getPhysicalWidth() != current.getPhysicalWidth() ||
                    mode.getPhysicalHeight() != current.getPhysicalHeight()) continue;
                float rate = mode.getRefreshRate();
                if (highest == null || rate > highest.getRefreshRate()) highest = mode;
                // 60 Hz suits 30 and 60; 40/45/50 take the lowest mode that is a whole multiple (40 -> 120, 45 -> 90).
                if (Math.abs(rate - 60f) < .01f && 60f % fpsValue() == 0f) { chosen = mode; break; }
                float multiple = rate / fpsValue();
                if (multiple >= 1f && Math.abs(multiple - Math.round(multiple)) < .0002f &&
                    (chosen == null || rate < chosen.getRefreshRate())) chosen = mode;
            }
            // No whole multiple (45 on a 60/120/144 Hz panel): the fastest mode keeps the uneven cadence finest.
            if (chosen == null && 60f % fpsValue() != 0f) chosen = highest;
        }
        displayRate = chosen == null ? 0f : chosen.getRefreshRate();
        options.preferredRefreshRate = displayRate;
        options.preferredDisplayModeId = chosen == null ? 0 : chosen.getModeId();
        if (!displayModeLogged) {
            displayModeLogged = true;
            android.util.Log.i("SplitSecond", "display-60=" + requestDisplay60 +
                " mode=" + options.preferredDisplayModeId + " refresh=" + displayRate);
        }
        getWindow().setAttributes(options);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeDisplayRates(fpsRates, displayRate > 0 ? displayRate : display.getRefreshRate());
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (fpsConfiguredByLauncher) nativeConfigure(fpsValue());
        applySurfaceFrameRate();
    }

    private void applySurfaceFrameRate() {
        if (Build.VERSION.SDK_INT >= 30 && surface != null && surface.getHolder().getSurface().isValid()) {
            surface.getHolder().getSurface().setFrameRate(Fps120.surfaceRate(fpsValue(), displayRate, requestDisplay60),
                Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
        }
    }

    /** Userdata `fps-limit` (also read by native code when no launcher value is set): the display mode follows it. */
    private float profileFpsLimit(float fallback) {
        File file = new File(ProfileStorage.profile(this), "fps-limit");
        try (java.io.BufferedReader reader = new java.io.BufferedReader(new java.io.FileReader(file))) {
            String value = reader.readLine();
            return value == null ? fallback : parseFps(value);
        } catch (java.io.IOException ignored) {
            return fallback;
        }
    }

    private boolean display60Enabled() {
        boolean enabled = !"0".equals(Launch.option(this, "display_60"));
        File flag = new File(ProfileStorage.profile(this), "display-60");
        try (java.io.BufferedReader reader = new java.io.BufferedReader(new java.io.FileReader(flag))) {
            String value = reader.readLine();
            if ("0".equals(value)) enabled = false;
            else if ("1".equals(value)) enabled = true;
        } catch (java.io.IOException ignored) { }
        return enabled;
    }

    private void pollRefreshRate() {
        // TODO(P6) rebind: retained Crashday native action mapping.
        int refresh = nativeRefreshRequest();
        if (refresh <= 0) return;
        for (float rate : fpsRates) if (Math.round(rate) == refresh) {
            displayRate = rate;
            preferences.edit().putFloat("displayRate", rate).apply();
            applyFps();
            break;
        }
    }

    String uiScaleLabel() { return uiScale + "%"; }

    void changeUiScale(int direction) {
        int[] values = {100, 125, 150};
        int index = 0;
        for (int i = 0; i < values.length; ++i) if (values[i] == uiScale) index = i;
        uiScale = values[(index + direction + values.length) % values.length];
        preferences.edit().putInt("uiScale", uiScale).apply();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeUiScale(uiScale);
    }

    void changeAspect(int direction) {
        aspectMode = Math.floorMod(aspectMode + direction, 3);
        preferences.edit().putInt("aspectMode", aspectMode).apply();
    }
    String renderScaleLabel() { return renderScale + "%"; }

    void changeRenderScale(int direction) {
        int[] values = {25, 50, 75, 100, 125, 150, 175, 200};
        int index = values.length - 1;
        for (int i = 0; i < values.length; ++i) if (values[i] == renderScale) index = i;
        renderScale = values[(index + direction + values.length) % values.length];
        preferences.edit().putInt("renderScale", renderScale).apply();
    }

    void changeLanguage(int direction) {
        int index = 0;
        for (int i = 0; i < LANGUAGES.length; ++i) if (LANGUAGES[i].equals(language)) index = i;
        String next = LANGUAGES[(index + direction + LANGUAGES.length) % LANGUAGES.length];
        if (!qaPreferences && !org.splitsecond.port.launcher.GameOptions.setLanguage(this, next)) {
            android.widget.Toast.makeText(this, tr("Could not save settings", "Не удалось сохранить настройки"), android.widget.Toast.LENGTH_LONG).show();
            return;
        }
        language = next;
        preferences.edit().putString("language", language).apply();
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        launch = Launch.attach(this);
        String qaProfile = getIntent() == null ? null : getIntent().getStringExtra("userdata");
        String preferencesSuffix = qaProfile != null && qaProfile.matches("userdata-[A-Za-z0-9_]+") ? "-" + qaProfile : "";
        qaPreferences = !preferencesSuffix.isEmpty();
        preferences = getSharedPreferences("port" + preferencesSuffix, MODE_PRIVATE);
        aspectMode = Math.max(0, Math.min(2, getIntent().getIntExtra("aspectMode", preferences.getInt("aspectMode", 0))));
        try { android.system.Os.setenv("SPLITSECOND_ASPECT", new String[]{"device", "16:9", "5:4"}[aspectMode], true); }
        catch (android.system.ErrnoException e) { throw new IllegalStateException(e); }
        graphicsQuality = getIntent().getIntExtra("graphicsQuality", preferences.getInt("graphicsQuality", DEFAULT_GRAPHICS_QUALITY));
        if (graphicsQuality < -1 || graphicsQuality > 3) graphicsQuality = DEFAULT_GRAPHICS_QUALITY;
        try { android.system.Os.setenv("SS_GRAPHICS_QUALITY", graphicsQuality < 0 ? "default" : Integer.toString(graphicsQuality), true); }
        catch (android.system.ErrnoException e) { throw new IllegalStateException(e); }
        pictureEnvironment();
        uiScale = getIntent().getIntExtra("uiScale", preferences.getInt("uiScale", 100));
        // The Android 11 GALILEO3 Vulkan driver can stall the heavy replay at full resolution.
        int defaultScale = Build.VERSION.SDK_INT == 30 && "ONYX".equalsIgnoreCase(Build.MANUFACTURER)
            && "GALILEO3".equals(Build.MODEL) && "vulkan".equals(launch.renderer()) ? 50 : 100;
        renderScale = getIntent().getIntExtra("renderScale", preferences.getInt("renderScale", defaultScale));
        if (uiScale != 100 && uiScale != 125 && uiScale != 150) uiScale = 100;
        if (renderScale < 25 || renderScale > 200 || renderScale % 25 != 0) renderScale = defaultScale;
        language = GameLanguage.validate(qaPreferences ? preferences.getString("language", "system") : launch.option("game_language"));
        runningLanguage = GameLanguage.resolve(language, Locale.getDefault());
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeLanguage(runningLanguage);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeUiScale(uiScale);
        steeringMode = preferences.getInt("steeringMode", DrivingControls.STEERING_ARROWS);
        if (steeringMode < 0 || steeringMode >= DrivingControls.STEERING_COUNT) steeringMode = DrivingControls.STEERING_ARROWS;
        instantSteering = preferences.getBoolean("instantSteering", false);
        aspectCorrection = getIntent().getBooleanExtra("aspectCorrection", preferences.getBoolean("aspectCorrection", true));
        turnSensitivity = Math.max(1, Math.min(20, preferences.getInt("turnSensitivity", 10)));
        controllerVibration = preferences.getBoolean("controllerVibration", true);
        deviceVibration = preferences.getBoolean("deviceVibration", true);
        vibration = new GameVibration(this);
        upscaler = getIntent().getIntExtra("upscaler", preferences.getInt("upscaler", 0));
        if (upscaler != 1) upscaler = 0;
        runningUpscaler = upscaler;
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeUpscaler(upscaler); nativeAspectCorrection(aspectCorrection); nativeInstantSteering(instantSteering);
        applyFieldOfView();
        nativeRenderScale(percent("render_scale"));
        nativeSlowMotion60("1".equals(org.splitsecond.port.launcher.PortOptions.value(this, "slow_motion_60")));
        steeringSensitivity = preferences.getInt("steeringSensitivity", 10);
        fpsQaOverride = qaProfile != null && getIntent().hasExtra("fpsLimit");
        parallelThreads = qaPreferences ? preferences.getBoolean("parallelThreads", true) : !"0".equals(launch.option("parallel_threads"));
        try {
            android.system.Os.setenv("SS_PARALLEL_GUEST", parallelThreads ? "1" : "0", true);
            android.system.Os.setenv("SS_QUARRY_ENABLED", "0".equals(launch.option("quarry_enabled")) ? "0" : "1", true);
            android.system.Os.setenv("SS_XBOX_MODES_ENABLED", GameFolders.xboxModesEnabled(launch.option("xbox_modes_enabled")) ? "1" : "0", true);
        }
        catch (android.system.ErrnoException e) { throw new IllegalStateException(e); }
        String launcherFpsOption = launch.option("fps_limit");
        fpsConfiguredByLauncher = fpsQaOverride || getIntent().hasExtra("launcherFpsLimit");
        requestDisplay60 = display60Enabled();
        float launcherFps = getIntent().getFloatExtra("launcherFpsLimit", parseFps(launcherFpsOption));
        fpsLimit = fpsQaOverride ? getIntent().getFloatExtra("fpsLimit", DEFAULT_FPS) : launcherFps;
        fpsLimit = allowedFps(fpsLimit);
        if (!fpsConfiguredByLauncher) fpsLimit = profileFpsLimit(fpsLimit);
        if (qaPreferences && !fpsQaOverride && preferences.contains("fpsLimit")) {
            fpsLimit = allowedFps(preferences.getInt("fpsLimit", DEFAULT_FPS));
            fpsConfiguredByLauncher = true;
        }
        fpsLimit = Fps120.effective(this, fpsLimit);
        nextFpsLimit = Math.round(fpsLimit);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setVolumeControlStream(android.media.AudioManager.STREAM_MUSIC);
        WindowManager.LayoutParams options = getWindow().getAttributes();
        if (Build.VERSION.SDK_INT >= 28) options.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= 30
            ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(options);
        if (Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);
        immersive();
        root = new GameRoot(this);
        root.setBackgroundColor(android.graphics.Color.BLACK);
        if (Build.VERSION.SDK_INT >= 29) root.setForceDarkAllowed(false);
        root.setOnApplyWindowInsetsListener((view, insets) -> {
            applySafeInsets(insets);
            return insets;
        });
        root.setPointerIcon(android.view.PointerIcon.getSystemIcon(this, android.view.PointerIcon.TYPE_NULL));
        surface = new SurfaceView(this);
        surface.setPivotX(0);
        surface.setPivotY(0);
        surface.setTranslationX(0);
        surface.setTranslationY(0);
        surface.setPointerIcon(root.getPointerIcon());
        surface.setOnTouchListener(this);
        surface.getHolder().addCallback(this);
        root.addView(surface);
        root.setSurface(surface);
        optionActions = new OptionActions(this);
        textInput = new TextInputView(this);
        textInput.setPointerIcon(root.getPointerIcon());
        textInput.setOnTouchListener(this);
        textInput.setFocusable(true);
        textInput.setFocusableInTouchMode(true);
        textInput.setVisibility(View.GONE);
        root.addView(textInput);
        drivingControls = new DrivingControls(this, preferencesSuffix);
        drivingControls.setSteeringMode(steeringMode);
        drivingControls.setSensitivity(steeringSensitivity);
        drivingControls.setEnabled(preferences.getBoolean("drivingEnabled", true));
        drivingControls.setPowerIconTap(preferences.getBoolean("powerIconTap", true));
        controlLayout = DrivingControls.validLayout(preferences.getInt("controlLayout", DrivingControls.IMMERSIVE));
        immersiveSteering = preferences.getInt("immersiveSteering", DrivingControls.IMMERSIVE_TILT) == DrivingControls.IMMERSIVE_EDGES ? DrivingControls.IMMERSIVE_EDGES : DrivingControls.IMMERSIVE_TILT;
        levelHorizon = preferences.getBoolean("levelHorizon", true);
        brakeHelp = loadBrakeHelp(preferencesSuffix);
        drivingControls.setBrakeHelp(brakeHelp);
        drivingControls.setImmersive(controlLayout, immersiveSteering, levelHorizon, false);
        if (qaPreferences) drivingControls.setTiltTest(new File(ProfileStorage.profile(this), "tilt-test"));
        root.addView(drivingControls);
        touchMenu = new TouchMenuController(this);
        pages = new GamePages(this, runningLanguage);
        continueButton = new TextView(this);
        continueButton.setText(tr("Continue", "Продолжить"));
        continueButton.setTextColor(0xFFFFFFFF);
        continueButton.setBackgroundColor(0xA0000000);
        continueButton.setTextSize(16);
        continueButton.setGravity(Gravity.CENTER);
        int continuePadding = Math.round(16 * getResources().getDisplayMetrics().density);
        continueButton.setPadding(continuePadding, continuePadding, continuePadding, continuePadding);
        continueButton.setOnClickListener(v -> touchMenu.skipCinematic());
        continueButton.setVisibility(View.GONE);
        root.addView(continueButton, new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.RIGHT));
        status = new TextView(this);
        status.setTextColor(0xFFFFFFFF);
        status.setBackgroundColor(0xC0000000);
        status.setTextSize(18);
        status.setPadding(24, 16, 24, 16);
        status.setGravity(Gravity.CENTER);
        status.setText("Загрузка SplitSecond…");
        cover = new LoadingCover(this, tr("Loading…", "Загрузка…"));
        root.addView(cover, new FrameLayout.LayoutParams(-1, -1));
        root.addView(status, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM));
        status.setVisibility(View.GONE);
        status.setOnClickListener(v -> {
            if (Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager() && !SplitSecondTextureBackend.isEmbedded()) {
                startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:" + getPackageName())));
            }
        });
        setContentView(root);
        ((android.hardware.input.InputManager) getSystemService(INPUT_SERVICE))
            .registerInputDeviceListener(deviceListener, handler);
        refreshFpsRates();
        applyFps();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeTouchMode(false);
        if (Build.VERSION.SDK_INT >= 33) {
            android.window.OnBackInvokedCallback callback = this::back;
            backCallback = callback;
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(0, callback);
        }
        syncMenu();
    }

    boolean introSeen() {
        return preferences.getBoolean("gamepadIntroSeen", "userdata".equals(ProfileStorage.profileName(this)));
    }

    void markIntroSeen() {
        preferences.edit().putBoolean("gamepadIntroSeen", true).apply();
    }

    int getWidth() { return root.getWidth(); }
    int getHeight() { return root.getHeight(); }

    void syncMenu() {
        // Native UI queries take the machine lock; rendering may be waiting for this surface.
        if (touchMenu == null || !gameReady || !surfaceReady || !activityResumed) return;
        if (touchEditor) {
            root.setRendererControls(false, false);
            drivingControls.setVisibility(View.VISIBLE);
            return;
        }
        touchMenu.syncNativeScene();
        syncGuestTextEditor();
        boolean activeRace = touchMenu.inGame() && !touchMenu.isPaused() && !touchMenu.awaitingRaceStart();
        continueButton.setVisibility(gameReady && touchMenu.isCinematic() ? View.VISIBLE : View.GONE);
        gamepad.setSteering(turnSensitivity, activeRace);
        secondPad.setSteering(turnSensitivity, activeRace);
        if (splitScreen && activeRace && hardwareInput) { // the keyboard of the lobby is player 2's now
            hardwareInput = false;
            drivingControls.setHardwareInput(false);
        }
        drivingControls.setInGame(activeRace);
        // TODO(P6) rebind: retained Crashday native action mapping.
        boolean showControls = drivingControls.isEnabled() && activeRace;
        // The menus are touched directly; the driving buttons belong to the race alone.
        boolean back = activeRace && drivingControls.getVisibility() != View.VISIBLE;
        drivingControls.setVisibility(activeRace ? View.VISIBLE : View.GONE);
        // TODO(P6) rebind: retained Crashday native action mapping.
        // Split/Second has no Crashday touch HUD patch.

        // TODO(P6) rebind: retained Crashday native action mapping.
        if (activeRace) nativeDriving(true);
        root.setRendererControls(activeRace && textInput.getVisibility() != View.VISIBLE &&
            status.getVisibility() != View.VISIBLE && continueButton.getVisibility() != View.VISIBLE, back);
    }

    void editPlayerName() {
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (nameDialog != null || inputDialog != null || nativeUiScene() != 0) return;
        cancelInput();
        android.widget.EditText field = new android.widget.EditText(this);
        field.setSingleLine(true);
        field.setInputType(android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        field.setImeOptions(android.view.inputmethod.EditorInfo.IME_ACTION_DONE |
            android.view.inputmethod.EditorInfo.IME_FLAG_NO_EXTRACT_UI | android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN |
            android.view.inputmethod.EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING);
        // TODO(P6) rebind: retained Crashday native action mapping.
        field.setText(new String(nativePlayerNameGet(), java.nio.charset.StandardCharsets.UTF_8));
        field.selectAll();
        int padding = Math.round(24 * getResources().getDisplayMetrics().density);
        FrameLayout container = new FrameLayout(this);
        container.setPadding(padding, 0, padding, 0);
        container.addView(field);
        nameDialog = new android.app.AlertDialog.Builder(this)
            .setTitle(tr("Player name", "Имя игрока"))
            .setView(container)
            .setNegativeButton(tr("Cancel", "Отмена"), null)
            .setPositiveButton(tr("Save", "Сохранить"), null).create();
        nameDialog.setOnDismissListener(dialog -> { nameDialog = null; immersive(); });
        nameDialog.setOnShowListener(dialog -> nameDialog.getButton(android.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
            String value = ProfileStorage.validPlayerName(field.getText().toString());
            if (value == null) {
                field.setError(tr("Enter a shorter name without line breaks or control characters", "Введите непустое короткое имя без переносов строк и управляющих символов"));
                return;
            }
            try {
                ProfileStorage.savePlayerName(this, value);
                // TODO(P6) rebind: retained Crashday native action mapping.
                nativePlayerName(value.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                nameDialog.dismiss();
            } catch (java.io.IOException error) {
                field.setError(tr("Could not save the name", "Не удалось сохранить имя"));
            }
        }));
        field.setOnEditorActionListener((view, action, event) -> {
            if (action != android.view.inputmethod.EditorInfo.IME_ACTION_DONE) return false;
            nameDialog.getButton(android.app.AlertDialog.BUTTON_POSITIVE).performClick();
            return true;
        });
        nameDialog.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE |
            WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
        nameDialog.show();
        field.requestFocus();
    }

    /** The notice for graphics quality 3 (GraphicsNotice): the level only doubles the picture, so High
     *  and, when it is not 100 yet, the render scale are offered instead. The pages (GamePages) call
     *  it after the player moved the quality to 3; the seen key is written when the dialog comes up.
     *  Input reaches the dialog's buttons only (dispatchKeyEvent, dispatchTouchEvent), the game under
     *  it gets nothing; onPause takes the dialog away, dismiss restores the immersive mode. */
    void offerQualityNotice() {
        java.util.Map<String, String> values = GraphicsNotice.offer(Integer.toString(graphicsQuality),
            org.splitsecond.port.launcher.PortOptions.value(this, "render_scale"));
        if (values == null || qualityDialog != null || isFinishing() || isDestroyed()) return;
        org.splitsecond.port.launcher.GameOptions.write(this, GraphicsNotice.SEEN, "1");
        String language = pages != null ? pages.code() : "en";
        qualityDialog = new android.app.AlertDialog.Builder(this)
            .setTitle(GraphicsNotice.title(language))
            .setMessage(GraphicsNotice.message(language, values.containsKey("render_scale")))
            .setPositiveButton(GraphicsNotice.accept(language), (dialog, which) -> applyQualityNotice(values))
            .setNegativeButton(GraphicsNotice.decline(language), null)
            .create();
        qualityDialog.setOnDismissListener(dialog -> { if (qualityDialog == dialog) qualityDialog = null; immersive(); });
        qualityDialog.show();
    }

    /** The accepted values, each through the pages' own change (OptionActions, as a manual step or
     *  set is): the game's preference, the port table and the live render scale agree, then the page
     *  is redrawn. */
    private void applyQualityNotice(java.util.Map<String, String> values) {
        qualityDialog = null;
        OptionActions actions = new OptionActions(this);
        for (java.util.Map.Entry<String, String> entry : values.entrySet()) {
            org.splitsecond.port.launcher.PortOptions.Row row = org.splitsecond.port.launcher.PortOptions.row(this,
                entry.getKey(), pages != null ? pages.gameLanguage() : "english");
            if (row == null) continue;
            for (int i = 0; i < row.values.length; ++i)
                if (row.values[i].equals(entry.getValue())) { actions.moveTo(row, i); break; }
        }
        if (pages != null) pages.push();
    }

    private void inputDevicesChanged() {
        if (vibration != null) vibration.refreshController(gamepad.deviceId());
        boolean external = GamepadInput.externalInputAttached();
        if (external != externalInputAttached) {
            externalInputAttached = external;
            inputPrompted = false;
            if (inputDialog != null) inputDialog.dismiss();
        }
        offerTouchVisibility();
    }

    private void offerTouchVisibility() {
        if (controlLayout == DrivingControls.IMMERSIVE) return; /* nothing on the screen to hide */
        if (inputPrompted || !gameReady || !activityResumed || touchEditor || textEditorActive || splitScreen ||
            nameDialog != null || inputDialog != null || qualityDialog != null) return;
        inputPrompted = true;
        if (preferences.getBoolean("touchInputPromptDisabled", false)) return;
        boolean external = GamepadInput.externalInputAttached();
        externalInputAttached = external;
        if (external != drivingControls.isEnabled()) return;
        cancelInput();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativePause(true);
        android.widget.CheckBox remember = new android.widget.CheckBox(this);
        remember.setText(tr("Don't ask again", "Больше не предлагать"));
        inputDialog = new android.app.AlertDialog.Builder(this)
            .setTitle(tr("On-screen controls", "Наэкранное управление"))
            .setMessage(external ? tr("A controller or keyboard is connected. Hide the on-screen controls?",
                "Подключён геймпад или клавиатура. Скрыть наэкранное управление?") :
                tr("No controller or keyboard detected. Show the on-screen controls?",
                "Геймпад или клавиатура не обнаружены. Показать наэкранное управление?"))
            .setView(remember)
            .setNegativeButton(tr("Keep current settings", "Оставить как есть"), null)
            .setPositiveButton(external ? tr("Hide", "Скрыть") : tr("Show", "Показать"), (dialog, which) -> {
                if (drivingControls.isEnabled() == external) toggleDriving();
            }).create();
        inputDialog.setOnDismissListener(dialog -> {
            preferences.edit().putBoolean("touchInputPromptDisabled", remember.isChecked()).apply();
            inputDialog = null;
            // TODO(P6) rebind: retained Crashday native action mapping.
            if (started && activityResumed && surfaceReady && !touchEditor) nativePause(false);
            immersive();
        });
        inputDialog.show();
    }

    private android.app.AlertDialog guestTextDialog;
    /** The game's name fields take A-Z, a-z and 0-9 only (the movie's own rule; the name is also the name of the save): the rest is written in Latin. */
    private static final String CYRILLIC = "абвгдеёжзийклмнопрстуфхцчшщъыьэюя";
    private static final String[] LATIN = {"a","b","v","g","d","e","e","zh","z","i","y","k","l","m","n","o","p","r","s","t","u","f","h","ts","ch",
        "sh","sch","","y","","e","yu","ya"};
    static String latinName(CharSequence text) {
        StringBuilder out = new StringBuilder();
        for (char c : java.text.Normalizer.normalize(text, java.text.Normalizer.Form.NFC).toCharArray()) {
            int index = CYRILLIC.indexOf(Character.toLowerCase(c));
            if (index >= 0) {
                String latin = LATIN[index];
                out.append(Character.isUpperCase(c) && !latin.isEmpty() ? Character.toUpperCase(latin.charAt(0)) + latin.substring(1) : latin);
            } else if (c >= '0' && c <= '9' || c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z') out.append(c);
            else {
                char base = java.text.Normalizer.normalize(String.valueOf(c), java.text.Normalizer.Form.NFD).charAt(0);
                if (base >= 'A' && base <= 'Z' || base >= 'a' && base <= 'z') out.append(base);
            }
        }
        return out.toString();
    }
    private static final int NAME_LENGTH = 16;

    /** A tap on a text field of the game (host/ss_ui_touch.c) opens the keyboard; Done writes the text into that field. */
    private void syncGuestTextEditor() {
        int taps = nativeUiState() >> 5;
        if (taps == fieldTaps) return;
        fieldTaps = taps;
        if (guestTextDialog != null || touchEditor || nameDialog != null || inputDialog != null || qualityDialog != null) return;
        boolean password = (nativeUiState() & 16) != 0;
        cancelInput();
        android.widget.EditText field = new android.widget.EditText(this);
        field.setSingleLine(true);
        // Fullscreen activity themes do not reliably size/style a bare dialog view.
        int spacing = Math.round(16 * getResources().getDisplayMetrics().density);
        field.setTextColor(0xFF202020);
        field.setHintTextColor(0xFF666666);
        field.setBackgroundColor(0xFFF5F5F5);
        field.setTextSize(18);
        field.setHint(password ? tr("Password", "Пароль") : tr("Name", "Имя"));
        field.setPadding(spacing, spacing / 2, spacing, spacing / 2);
        field.setMinHeight(spacing * 3);
        android.widget.FrameLayout container = new android.widget.FrameLayout(this);
        container.setPadding(spacing, spacing / 2, spacing, spacing / 2);
        container.addView(field, new FrameLayout.LayoutParams(-1, -2));
        // The visible-password kind keeps keyboards from composing words, so every letter passes the filter at once.
        field.setInputType(android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS |
            android.text.InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
        field.setTypeface(android.graphics.Typeface.DEFAULT);
        field.setFilters(new android.text.InputFilter[]{(source, start, end, dest, from, to) -> {
            CharSequence typed = source.subSequence(start, end);
            String latin = password ? typed.toString().replaceAll("[^ -~]", "") : latinName(typed);
            return latin.contentEquals(typed) ? null : latin;
        }, new android.text.InputFilter.LengthFilter(NAME_LENGTH)});
        field.setImeOptions(android.view.inputmethod.EditorInfo.IME_ACTION_DONE | android.view.inputmethod.EditorInfo.IME_FLAG_NO_EXTRACT_UI |
            android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN);
        // The game's own filter for bad words has put asterisks there: start again.
        String now = password ? "" : latinName(nativeUiText());
        field.setText(now);
        field.setSelection(field.length());
        android.app.AlertDialog dialog = new android.app.AlertDialog.Builder(this).setView(container)
            .setPositiveButton(tr("Done", "Готово"), (d, which) -> {
                nativeUiTextSet(field.getText().toString(), false);
                if (!password) handler.postDelayed(this::checkGuestText, 500);
            })
            .setNegativeButton(tr("Cancel", "Отмена"), null).create();
        guestTextDialog = dialog;
        dialog.setOnDismissListener(d -> { if (guestTextDialog == dialog) guestTextDialog = null; immersive(); });
        // Resize can leave zero height for AlertDialog's weighted custom panel above a landscape keyboard; pan keeps the field measurable.
        dialog.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_PAN);
        dialog.setOnShowListener(d -> {
            field.requestFocus();
            ((android.view.inputmethod.InputMethodManager) getSystemService(INPUT_METHOD_SERVICE))
                .showSoftInput(field, android.view.inputmethod.InputMethodManager.SHOW_IMPLICIT);
        });
        field.setOnEditorActionListener((v, action, event) -> {
            if (action != android.view.inputmethod.EditorInfo.IME_ACTION_DONE && (event == null || event.getAction() != KeyEvent.ACTION_DOWN)) return false;
            dialog.getButton(android.app.AlertDialog.BUTTON_POSITIVE).performClick();
            return true;
        });
        dialog.show();
    }

    /** The game replaces a name that its word filter refuses by asterisks: say so, or the profile gets that name. */
    private void checkGuestText() {
        String now = nativeUiText();
        if (now.isEmpty() || !now.replace("*", "").isEmpty()) return;
        nativeUiTextSet("", false);
        android.widget.Toast.makeText(this, tr("The game's word filter refuses this name. Please choose another one.",
            "Фильтр слов игры не принимает это имя. Введите другое."), android.widget.Toast.LENGTH_LONG).show();
    }

    void openTextEditor() {
        if (textEditorActive) return;
        cancelInput();
        textEditorActive = true;
        int generation = ++textGeneration;
        textInput.setVisibility(View.VISIBLE);
        textInput.requestFocus();
        textInput.postDelayed(() -> {
            if (!textEditorActive || generation != textGeneration) return;
            android.view.inputmethod.InputMethodManager manager =
                (android.view.inputmethod.InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
            manager.restartInput(textInput);
            manager.showSoftInput(textInput, android.view.inputmethod.InputMethodManager.SHOW_IMPLICIT);
        }, 250);
    }

    void closeTextEditor() {
        if (!textEditorActive) return;
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeTextEditorClose();
        textEditorActive = false;
        ++textGeneration;
        ((android.view.inputmethod.InputMethodManager) getSystemService(INPUT_METHOD_SERVICE))
            .hideSoftInputFromWindow(textInput.getWindowToken(), 0);
        textInput.clearFocus();
        textInput.setVisibility(View.GONE);
    }

    /** A new process with the settings stored now. */
    void restartGame() {
        if (!preferences.edit().putInt("aspectMode", aspectMode).putInt("renderScale", renderScale).putString("language", language).commit()) {
            android.widget.Toast.makeText(this, tr("Could not save settings", "Не удалось сохранить настройки"), android.widget.Toast.LENGTH_LONG).show();
            return;
        }
        cancelInput();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativePause(true);
        Intent restart = new Intent(getIntent()).setClass(this, RestartActivity.class)
            .putExtra("restartPid", android.os.Process.myPid());
        restart.removeExtra("aspectMode");
        restart.removeExtra("renderScale");
        restart.removeExtra("uiScale");
        restart.removeExtra("upscaler");
        restart.removeExtra("graphicsQuality");
        restart.removeExtra("fpsLimit");
        restart.putExtra("launcherFpsLimit", (float) nextFpsLimit);
        startActivity(restart);
        finish();
    }

    void changeSteeringMode(int direction) {
        int next = Math.floorMod(steeringMode + direction, DrivingControls.STEERING_COUNT);
        steeringMode = next;
        if (!drivingControls.isEditing()) preferences.edit().putInt("steeringMode", next).apply();
        drivingControls.setSteeringMode(next);
    }

    String steeringName() {
        String[] english = {"Stick", "Two buttons", "Tilting the phone", "Steering wheel"};
        String[] russian = {"Стик", "Две кнопки", "Наклон телефона", "Руль"};
        return tr(english[steeringMode], russian[steeringMode]);
    }



    void toggleInstantSteering() {
        instantSteering = !instantSteering;
        preferences.edit().putBoolean("instantSteering", instantSteering).apply();
        nativeInstantSteering(instantSteering);
    }

    void toggleAspectCorrection() {
        aspectCorrection = !aspectCorrection;
        preferences.edit().putBoolean("aspectCorrection", aspectCorrection).apply();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeAspectCorrection(aspectCorrection);
    }

    void changeUpscaler(int direction) {
        upscaler = Math.floorMod(upscaler + direction, 2);
        preferences.edit().putInt("upscaler", upscaler).apply();
    }

    void changeGraphicsQuality(int direction) {
        // The order of the option table: the game's GfxQuality tiers from low to high.
        int[] values = {0, 1, 2, 3};
        int index = 0;
        for (int i = 0; i < values.length; ++i) if (values[i] == graphicsQuality) index = i;
        graphicsQuality = values[Math.floorMod(index + direction, values.length)];
        preferences.edit().putInt("graphicsQuality", graphicsQuality).apply();
    }

    String upscalerName() {
        if (upscaler == 0) return tr("Off", "Выкл");
        String name = "FSR 1 + MSAA";
        if (renderScale > 100) return name + tr(" (inactive above 100%)", " (неактивен при >100%)");
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (upscaler == runningUpscaler && nativeUpscalerStatus() < 0) return name + tr(" (unavailable)", " (недоступен)");
        return name;
    }

    void changeSensitivity(int direction) {
        steeringSensitivity += direction;
        if (steeringSensitivity > 20) steeringSensitivity = 1;
        if (steeringSensitivity < 1) steeringSensitivity = 20;
        preferences.edit().putInt("steeringSensitivity", steeringSensitivity).apply();
        drivingControls.setSensitivity(steeringSensitivity);
    }

    String sensitivityName() {
        return steeringSensitivity + " (" + DrivingControls.fullLockDegrees(steeringSensitivity) + "°)";
    }

    void changeTurnSensitivity(int direction) {
        turnSensitivity = Math.floorMod(turnSensitivity - 1 + direction, 20) + 1;
        preferences.edit().putInt("turnSensitivity", turnSensitivity).apply();
        boolean driving = touchMenu.inGame() && !touchMenu.isPaused() && !touchMenu.awaitingRaceStart();
        gamepad.setSteering(turnSensitivity, driving);
        secondPad.setSteering(turnSensitivity, driving);
    }

    void toggleControllerVibration() {
        controllerVibration = !controllerVibration;
        preferences.edit().putBoolean("controllerVibration", controllerVibration).apply();
        // TODO(P6) rebind: retained Crashday native action mapping.
        vibration.stop(); nativeRumble(true);
    }

    void applyFieldOfView() {
        try { nativeFieldOfView(Integer.parseInt(org.splitsecond.port.launcher.PortOptions.value(this, "field_of_view"))); }
        catch (NumberFormatException error) { nativeFieldOfView(100); }
    }

    /** The number of an option like "80"; "auto" is 0. */
    int percent(String key) {
        try { return Integer.parseInt(org.splitsecond.port.launcher.PortOptions.value(this, key)); }
        catch (NumberFormatException error) { return 0; }
    }

    /** The layout of the race controls and what belongs to it. Works at once, also from the pause. */
    void changeControlLayout(int direction) {
        controlLayout = Math.floorMod(controlLayout + (direction < 0 ? -1 : 1), DrivingControls.LAYOUT_COUNT);
        preferences.edit().putInt("controlLayout", controlLayout).apply();
        drivingControls.setImmersive(controlLayout, immersiveSteering, levelHorizon, true);
    }
    void changeImmersiveSteering() {
        if (!drivingControls.hasTiltSensor()) return;
        immersiveSteering = immersiveSteering == DrivingControls.IMMERSIVE_TILT ? DrivingControls.IMMERSIVE_EDGES : DrivingControls.IMMERSIVE_TILT;
        preferences.edit().putInt("immersiveSteering", immersiveSteering).apply();
        drivingControls.setImmersive(controlLayout, immersiveSteering, levelHorizon, true);
    }
    private int loadBrakeHelp(String preferencesSuffix) {
        int saved = preferences.getInt("brakeHelp", CornerHelp.DEFAULT);
        if (preferences.getBoolean("brakeHelpMigrated", false)) return CornerHelp.valid(saved);
        int offer = saved == 4 ? getSharedPreferences("corner_help_offer" + preferencesSuffix, MODE_PRIVATE)
            .getInt("cornerHelpOffer", 0) : 0;
        int value = CornerHelp.migrate(saved, offer);
        preferences.edit().putInt("brakeHelp", value).putBoolean("brakeHelpMigrated", true).apply();
        return value;
    }
    void changeBrakeHelp(int direction) {
        brakeHelp = CornerHelp.next(brakeHelp, direction);
        preferences.edit().putInt("brakeHelp", brakeHelp).apply();
        drivingControls.setBrakeHelp(brakeHelp);
    }
    void toggleLevelHorizon() {
        levelHorizon = !levelHorizon;
        preferences.edit().putBoolean("levelHorizon", levelHorizon).apply();
        drivingControls.setImmersive(controlLayout, immersiveSteering, levelHorizon, false);
    }

    void togglePowerIconTap() {
        drivingControls.setPowerIconTap(!drivingControls.powerIconTap());
        preferences.edit().putBoolean("powerIconTap", drivingControls.powerIconTap()).apply();
    }

    void toggleDeviceVibration() {
        deviceVibration = !deviceVibration;
        preferences.edit().putBoolean("deviceVibration", deviceVibration).apply();
        // TODO(P6) rebind: retained Crashday native action mapping.
        vibration.stop(); nativeRumble(true);
    }

    /** Profile data-dir flag (not filesDir). Valid 0/1 overrides the saved player choice for this launch. */
    private String skipIntroProfileFlag() {
        File flag = new File(ProfileStorage.profile(this), "skip-intro");
        try (java.io.FileInputStream in = new java.io.FileInputStream(flag)) {
            byte[] raw = new byte[8];
            int n = in.read(raw);
            if (n < 1) return null;
            if (raw[0] != '0' && raw[0] != '1') return null;
            if (n > 1 && raw[1] != '\n' && raw[1] != '\r') return null;
            return raw[0] == '1' ? "1" : "0";
        } catch (java.io.IOException e) {
            return null;
        }
    }

    boolean skipsIntro() {
        String forced = skipIntroProfileFlag();
        return forced != null ? "1".equals(forced) : launch.skipIntro();
    }

    void toggleSkipIntro() {
        boolean next = !launch.skipIntro();
        if (!launch.setSkipIntro(next)) {
            android.widget.Toast.makeText(this, tr("Could not save settings", "Не удалось сохранить настройки"), android.widget.Toast.LENGTH_LONG).show();
            return;
        }
    }
    /** Guest threads run at the same time (SS_PARALLEL_GUEST). Saved for the next start: the launcher's option, or the test profile's own. */
    void toggleParallelThreads() {
        boolean next = !parallelThreads;
        if (!qaPreferences && !org.splitsecond.port.launcher.GameOptions.set(this, "parallel_threads", next ? "1" : "0")) {
            android.widget.Toast.makeText(this, tr("Could not save settings", "Не удалось сохранить настройки"), android.widget.Toast.LENGTH_LONG).show();
            return;
        }
        parallelThreads = next;
        preferences.edit().putBoolean("parallelThreads", next).apply();
    }
    /** The launcher's frame limit. Saved for the next start, like the row above: the display mode is chosen at the start. */
    int nextFpsLimit() { return nextFpsLimit; }
    boolean parallelThreads() { return parallelThreads; }
    void changeFpsLimit(int direction) {
        int next = Fps120.next(this, nextFpsLimit, direction);
        if (!qaPreferences && !org.splitsecond.port.launcher.GameOptions.set(this, "fps_limit", Integer.toString(next))) {
            android.widget.Toast.makeText(this, tr("Could not save settings", "Не удалось сохранить настройки"), android.widget.Toast.LENGTH_LONG).show();
            return;
        }
        nextFpsLimit = next;
        if (qaPreferences) preferences.edit().putInt("fpsLimit", next).apply();
    }
    void calibrateTilt() { drivingControls.calibrate(); }

    String tr(String english, String russian) {
        /* A newly chosen language starts with the next start, for the game and for the port together. */
        return PortText.get(runningLanguage != null ? runningLanguage : language, english, russian);
    }

    void openTouchEditor() { openTouchEditor(DrivingControls.DRIVING); }


    private void openTouchEditor(int layout) {
        if (touchEditor) return;
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (started) nativePause(true);
        touchEditor = true;
        cancelInput();
        drivingControls.beginEdit(layout);
        drivingControls.setVisibility(View.VISIBLE);
    }

    void closeTouchEditor(boolean save) {
        if (!touchEditor) return;
        drivingControls.endEdit(save);
        preferences.edit().putInt("steeringMode", steeringMode).apply();
        touchEditor = false;
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (started && activityResumed && surfaceReady) nativePause(false);
        syncMenu();
    }

    void toggleDriving() {
        drivingControls.setEnabled(!drivingControls.isEnabled());
        preferences.edit().putBoolean("drivingEnabled", drivingControls.isEnabled()).apply();
        syncMenu();
    }

    void menuHeldKey(int vk, boolean down) { if (touchMenu != null) touchMenu.heldKey(vk,down); }

    void onDrivingPause() { back(); syncMenu(); }

    // The game sees one pad and knows it as player 1's or player 2's, so START of a pad that joined as player 2
    // reached nobody. In a race it takes the way of the pause button on the screen. The release belongs to
    // whoever got the press, or the pad would keep START held down.
    private boolean driveStart(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
            startTaken = touchMenu != null && touchMenu.inGame() && !touchMenu.awaitingRaceStart();
            if (startTaken) onDrivingPause();
            return startTaken;
        }
        boolean taken = startTaken;
        if (event.getAction() == KeyEvent.ACTION_UP) startTaken = false;
        return taken;
    }

    private void startIfReady() {
        if (started || !surfaceReady || !activityResumed || surface == null ||
            !surface.getHolder().getSurface().isValid()) return;
        if (SplitSecondTextureBackend.isEmbedded()) {
            refuse("Выберите внешние файлы игры в лаунчере.");
            return;
        }
        File game = launch.folder("game");
        File images = new File("/apk/SplitSecond/images");
        if (Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager()) {
            refuse("Для внешней копии нужен доступ к файлам игры. Нажмите здесь и разрешите доступ.");
            return;
        }
        if (launch.archiveProblem() != null) { refuse(launch.archiveProblem()); return; }
        if (game == null || !launch.mounted("game") && !new File(game, "data/resident.ark").isFile()) {
            refuse("Не найдены файлы SplitSecond. Выберите их в лаунчере.");
            return;
        }
        File userdata = ProfileStorage.profile(this);
        String folderProblem = LauncherHooks.launchProblem(this, launch.distribution(), game);
        if (folderProblem != null) { refuse(folderProblem); return; }
        try {
            ProfileStorage.migrate(this);
        } catch (Exception e) {
            refuse("Не удалось перенести профиль: " + e.getMessage());
            return;
        }
        launch.starting();
        try {
            // TODO(P6) rebind: retained Crashday native action mapping.
            nativePlayerName(ProfileStorage.playerName(this).getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (java.io.IOException error) {
            android.util.Log.w("SplitSecond", "Could not read the player name; using the default", error);
            // TODO(P6) rebind: retained Crashday native action mapping.
            nativePlayerName(new byte[0]);
        }
        boolean crashTest = getIntent().getBooleanExtra("crashTest", false) && ProfileStorage.profileName(this).startsWith("userdata-");
        fpsOverlay = FpsOverlay.create(this, launch.option("fps_counter"), GameActivity::nativeFrameTimes,
            () -> launch.renderer() == null ? "gles" : launch.renderer(),
            // TODO(P6) rebind: retained Crashday native action mapping.
            () -> fpsValue(), GameActivity::nativeGpuStrings);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeHudEnabled(fpsOverlay != null);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeOnline("1".equals(org.splitsecond.port.launcher.PortOptions.value(this, "online")),
            org.splitsecond.port.launcher.PortOptions.value(this, "online_server"),
            org.splitsecond.port.launcher.PortOptions.value(this, "online_name"),
            org.splitsecond.port.launcher.PortOptions.value(this, "online_relay"), getFilesDir().getAbsolutePath());
        int error = nativeStart(game.getAbsolutePath(), images.getAbsolutePath(), userdata.getAbsolutePath(), getAssets(), crashTest, renderScale);
        if (error != 0) { refuse("Ошибка запуска: " + error); return; }
        applyCheats();
        if (fpsOverlay != null) {
            root.addView(fpsOverlay, 1, new FrameLayout.LayoutParams(-1, -1));
            fpsOverlay.start();
        }
        workshopPrepared = true;
        started = true;
        SessionService.watch(this, language);
        status.setText("Загрузка SplitSecond…");
        handler.post(progress);
    }

    /** The first menu has been reached (it takes input now, or did). Before that only films and the title are on. */
    boolean menusStarted() { return (nativeUiState() & 1) != 0; }

    /** With the films skipped the loading picture stays until the first menu, so nothing of the skipped steps is seen. */
    private void uncover() {
        if (cover == null) return;
        String forced = skipIntroProfileFlag();
        boolean skip = forced != null ? "1".equals(forced) : launch.skipIntro();
        long now = android.os.SystemClock.elapsedRealtime();
        if (coverSince == 0) coverSince = now;
        if (skip && !menusStarted() && now - coverSince < 90000) return;
        android.util.Log.i("SplitSecond", "[cover] removed " + (now - coverSince) + " ms after the first frame, menu=" + menusStarted());
        removeCover();
    }

    private void removeCover() {
        if (cover == null) return;
        root.removeView(cover);
        cover = null;
    }

    private void refuse(String reason) {
        status.setText(reason);
        status.setVisibility(View.VISIBLE);
        launch.failed(reason);
    }

    void prepareControllerForRace() {
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeDriving(true);
    }

    static native void nativeCancelInput();

    @Override public void surfaceCreated(SurfaceHolder holder) {
        android.util.Log.i("SplitSecondLifecycle", "surfaceCreated");
        surfaceReady = true;
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeSurface(holder.getSurface());
        applySurfaceFrameRate();
        startIfReady();
    }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        android.util.Log.i("SplitSecondLifecycle", "surfaceChanged " + width + "x" + height);
        cancelInput();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeSurface(holder.getSurface());
        applySurfaceFrameRate();
        startIfReady();
    }
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        android.util.Log.i("SplitSecondLifecycle", "surfaceDestroyed started=" + started + " gameReady=" + gameReady);
        surfaceReady = false;
        cancelInput();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeSurface(null);
    }
    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        android.util.Log.i("SplitSecondLifecycle", "onNewIntent started=" + started);
        if (!started) {
            setIntent(intent);
        } else if (gameReady) {
            launch = Launch.attach(this);
            launch.firstFrame(root);
        }
    }

    private static synchronized void setLanContext(android.content.Context context) {
        lanContext = context;
        updateLanLocks();
    }

    // Socket callbacks run on guest threads. Recheck the latest count under
    // the same monitor as resume/pause so a late callback cannot undo pause.
    private static synchronized void updateLanLocks() {
        boolean wanted = lanContext != null && nativeLan();
        if (!wanted) {
            if (lanLock != null && lanLock.isHeld()) lanLock.release();
            if (lanWifiLock != null && lanWifiLock.isHeld()) lanWifiLock.release();
            return;
        }
        try {
            if (lanLock == null || lanWifiLock == null) {
                android.net.wifi.WifiManager wifi = (android.net.wifi.WifiManager) lanContext.getSystemService(WIFI_SERVICE);
                if (wifi != null) {
                    lanLock = wifi.createMulticastLock("SplitSecond LAN discovery");
                    lanLock.setReferenceCounted(false);
                    lanWifiLock = wifi.createWifiLock(android.net.wifi.WifiManager.WIFI_MODE_FULL_HIGH_PERF, "SplitSecond LAN session");
                    lanWifiLock.setReferenceCounted(false);
                }
            }
            if (lanLock != null && !lanLock.isHeld()) lanLock.acquire();
            if (lanWifiLock != null && !lanWifiLock.isHeld()) lanWifiLock.acquire();
        } catch (RuntimeException e) { android.util.Log.w("SplitSecond", "LAN discovery lock unavailable", e); }
    }

    @Override public void onResume() {
        super.onResume();
        if (fpsOverlay != null) fpsOverlay.start();
        activityResumed = true;
        setLanContext(getApplicationContext());
        if (started) SessionService.watch(this, language);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeRumble(true);
        vibration.refreshController(gamepad.deviceId());
        handler.removeCallbacks(vibrationPoll);
        handler.post(vibrationPoll);
        android.util.Log.i("SplitSecondLifecycle", "onResume started=" + started);
        if (surface != null && surface.getHolder().getSurface().isValid()) {
            surfaceReady = true;
            // TODO(P6) rebind: retained Crashday native action mapping.
            nativeSurface(surface.getHolder().getSurface());
            startIfReady();
        }
        immersive();
        root.requestApplyInsets();
        refreshFpsRates();
        applyFps();
        drivingControls.setSteeringMode(steeringMode);
        drivingControls.setSensitivity(steeringSensitivity);
        drivingControls.setSensorActive(true);
        drivingControls.setEnabled(drivingControls.isEnabled());
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeDriving(touchMenu.inGame());
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativePause(touchEditor || inputDialog != null);
        syncMenu();
        inputDevicesChanged();
    }
    @Override public void onTrimMemory(int level) {
        android.util.Log.w("SplitSecondMemory", "onTrimMemory level=" + level);
        super.onTrimMemory(level);
    }
    @Override public void onLowMemory() {
        android.util.Log.w("SplitSecondMemory", "onLowMemory");
        super.onLowMemory();
    }
    @Override public void onPause() {
        activityResumed = false;
        if (root != null) root.setRendererControls(false, false);
        // Programmatic closure must allow reopen; pending submit survives until resume.
        if (guestTextDialog != null) guestTextDialog.dismiss();
        if (qualityDialog != null) qualityDialog.dismiss();
        if (drivingControls != null) drivingControls.setSensorActive(false);
        if (fpsOverlay != null) fpsOverlay.stop();
        handler.removeCallbacks(vibrationPoll);
        // TODO(P6) rebind: retained Crashday native action mapping.
        vibration.stop(); nativeRumble(true);
        setLanContext(null);
        android.util.Log.i("SplitSecondLifecycle", "onPause started=" + started);
        closeTextEditor();
        cancelWindowInput();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeDriving(false);
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativePause(true);
        if (started && nativeSession()) SessionService.start(this, language);
        if (started) nativeBackground();
        super.onPause();
    }
    @Override protected void onDestroy() {
        handler.removeCallbacks(vibrationPoll);
        if (vibration != null) vibration.stop();
        cancelWindowInput();
        ((android.hardware.input.InputManager) getSystemService(INPUT_SERVICE)).unregisterInputDeviceListener(deviceListener);
        drivingControls.setEnabled(false);
        if (Build.VERSION.SDK_INT >= 33 && backCallback != null)
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback((android.window.OnBackInvokedCallback) backCallback);
        if (started && isFinishing() && !isChangingConfigurations()) SessionService.closeTask(this);
        super.onDestroy();
    }

    private boolean mouseMotion(View view, MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL) {
            cancelInput();
            return true;
        }
        if (action != MotionEvent.ACTION_DOWN && action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_MOVE &&
            action != MotionEvent.ACTION_HOVER_MOVE && action != MotionEvent.ACTION_BUTTON_PRESS &&
            action != MotionEvent.ACTION_BUTTON_RELEASE && action != MotionEvent.ACTION_SCROLL) return false;
        float x = pointerX(event.getRawX()), y = pointerY(event.getRawY());
        int next = event.getButtonState();
        if (action == MotionEvent.ACTION_DOWN && next == 0) next = MotionEvent.BUTTON_PRIMARY;
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (action == MotionEvent.ACTION_DOWN && next == MotionEvent.BUTTON_PRIMARY && nativeProfileHit(x, y))
            profileClick = true;
        if (profileClick) {
            if (action == MotionEvent.ACTION_UP) {
                profileClick = false;
                // TODO(P6) rebind: retained Crashday native action mapping.
                if (nativeProfileHit(x, y)) editPlayerName();
            }
            return true;
        }
        boolean paused = touchMenu.isPaused();
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (!paused) nativePointer(x, y, false);
        boolean pauseClick = paused && (mouseButtons & MotionEvent.BUTTON_PRIMARY) != 0 &&
            (next & MotionEvent.BUTTON_PRIMARY) == 0;
        for (int i = 0; i < 5; ++i) {
            if (paused && i == 0) continue; // The race HUD uses the same original hit test as touch.
            int bit = 1 << i;
            // TODO(P6) rebind: retained Crashday native action mapping.
            if ((next & bit) != (mouseButtons & bit)) nativeMouseButton(i, (next & bit) != 0);
        }
        mouseButtons = next;
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (pauseClick && nativeRaceMenuSelect(x, y)) {
            // TODO(P6) rebind: retained Crashday native action mapping.
            nativeKey(13, true);
            // TODO(P6) rebind: retained Crashday native action mapping.
            nativeKey(13, false);
        }
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (action == MotionEvent.ACTION_SCROLL) nativeWheel(Math.round(event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 120));
        return true;
    }

    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        if (nameDialog != null || inputDialog != null || qualityDialog != null) return super.dispatchTouchEvent(event);
        if (!event.isFromSource(InputDevice.SOURCE_MOUSE) && event.getActionMasked() == MotionEvent.ACTION_DOWN) {
            nativeController(0x10000000, 0, 0, 0, 0, 0, 0);
            drivingControls.setPadInUse(false);
        }
        if (event.isFromSource(InputDevice.SOURCE_MOUSE)) {
            hardwareInput();
            if (touchEditor) return drivingControls.handleMotion(event);
            return mouseMotion(surface, event);
        }
        if (hardwareInput && event.getActionMasked() == MotionEvent.ACTION_DOWN) {
            cancelInput();
            hardwareInput = false;
            drivingControls.setHardwareInput(false);
            syncMenu();
        }
        return super.dispatchTouchEvent(event);
    }

    @Override public boolean onTouch(View view, MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_CANCEL && !touchEditor) {
            drivingControls.release(); touchMenu.cancelGesture(); return true;
        }
        if (touchEditor) return drivingControls.handleMotion(event);
        if ((event.getSource() & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) {
            hardwareInput();
            return mouseMotion(view, event);
        }
        // Editor picture buttons require the original mouse-present state.
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeTouchMode(!touchMenu.isEditor());
        if (touchMenu.menuLayout()) return touchMenu.handleMotion(event);
        if (drivingControls.getVisibility() == View.VISIBLE && drivingControls.handleMotion(event)) {
            return true;
        }
        return touchMenu.handleMotion(event);
    }

    private void hardwareInput() {
        // In a split-screen race the keys are player 2's and player 1 goes on touching.
        if (splitScreen && touchMenu.inGame() && !touchMenu.isPaused()) return;
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeTouchMode(false);
        if (hardwareInput) return;
        cancelInput();
        hardwareInput = true;
        drivingControls.setHardwareInput(true);
        syncMenu();
    }

    private void padInUse(int id) {
        int state = splitPads();
        boolean firstOwnsTouchPlayer = (state & (DrivingControls.RACE_TWO_PADS | DrivingControls.RACE_PAD_LATE)) == DrivingControls.RACE_TWO_PADS;
        if (!splitScreen || id == (firstOwnsTouchPlayer ? firstId : secondId)) drivingControls.setPadInUse(true);
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (nameDialog != null || inputDialog != null || qualityDialog != null) return super.dispatchGenericMotionEvent(event);
        if (event.isFromSource(InputDevice.SOURCE_JOYSTICK)) {
            if (touchEditor) return true;
            GamepadInput pad = pad(event.getDeviceId(), false);
            if (pad != null && GamepadInput.moved(event)) padInUse(event.getDeviceId());
            return pad == null || pad.motion(event) || super.dispatchGenericMotionEvent(event);
        }
        if (event.isFromSource(InputDevice.SOURCE_MOUSE)) {
            hardwareInput();
            if (touchEditor) return true;
            return mouseMotion(surface, event) || super.dispatchGenericMotionEvent(event);
        }
        return super.dispatchGenericMotionEvent(event);
    }

    private void back() {
        if (!started) {
            if (launch != null) {
                Launch.openLauncher(this, launch.distribution());
                finish();
            } else {
                super.onBackPressed();
            }
            return;
        }
        if (textEditorActive) closeTextEditor();
        else if (touchEditor) closeTouchEditor(false);
        else {
            touchMenu.syncNativeScene();
            touchMenu.onBack();
        }
    }

    @Override public void onBackPressed() { back(); }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (nameDialog != null || inputDialog != null || qualityDialog != null) return super.dispatchKeyEvent(event);
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (event.getAction() == KeyEvent.ACTION_MULTIPLE && event.getCharacters() != null && nativeTextEditorWanted()) {
            // TODO(P6) rebind: retained Crashday native action mapping.
            nativeText(event.getCharacters());
            return true;
        }
        if (GamepadInput.isController(event)) {
            if (touchEditor) return true;
            if (event.getAction() == KeyEvent.ACTION_DOWN && !event.isCanceled() && event.getRepeatCount() == 0 &&
                (GamepadInput.button(event.getKeyCode()) != 0 || event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_L2 ||
                 event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_R2)) padInUse(event.getDeviceId());
            if (GamepadInput.button(event.getKeyCode()) == 0x0010 && event.getAction() == KeyEvent.ACTION_DOWN &&
                !event.isCanceled() && event.getRepeatCount() == 0) {
                GamepadInput activePad = pad(event.getDeviceId(), true);
                if (activePad != null) activePad.promptSource();
            }
            if (GamepadInput.button(event.getKeyCode()) == 0x0010 && driveStart(event)) return true;
            GamepadInput pad = pad(event.getDeviceId(), event.getAction() == KeyEvent.ACTION_DOWN && KeyEvent.isGamepadButton(event.getKeyCode()));
            if (pad == null ? GamepadInput.button(event.getKeyCode()) != 0 : pad.key(event)) {
                if (GamepadInput.button(event.getKeyCode()) == 0x0010 && event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
                    syncMenu();
                }
                return true;
            }
        }
        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_UP) back();
            return true;
        }
        int vk = virtualKey(event.getKeyCode());
        if (vk == 0) return super.dispatchKeyEvent(event);
        if (event.getAction() == KeyEvent.ACTION_DOWN && !event.isCanceled()) {
            nativeController(0x10000001, 0, 0, 0, 0, 0, 0);
            drivingControls.setPadInUse(false);
        }
        hardwareInput();
        if (vk == 27) {
            if (event.getAction() == KeyEvent.ACTION_UP) back();
            return true;
        }
        if (touchEditor) return true;
        int character = event.getUnicodeChar();
        if (!event.isCtrlPressed() && !event.isAltPressed() && character >= 32 &&
            // TODO(P6) rebind: retained Crashday native action mapping.
            Character.isValidCodePoint(character) && nativeTextEditorWanted()) {
            // TODO(P6) rebind: retained Crashday native action mapping.
            if (event.getAction() == KeyEvent.ACTION_DOWN) nativeText(new String(Character.toChars(character)));
            return true;
        }
        // TODO(P6) rebind: retained Crashday native action mapping.
        if (!splitScreen && (vk == 37 || vk == 39)) nativeSteeringDigital(true);
        keyboardId = event.getDeviceId();
        // TODO(P6) rebind: retained Crashday native action mapping.
        nativeKey(vk, event.getAction() == KeyEvent.ACTION_DOWN);
        return true;
    }

    private final class TextInputView extends View {
        TextInputView(android.content.Context context) { super(context); }

        @Override public android.view.inputmethod.InputConnection onCreateInputConnection(android.view.inputmethod.EditorInfo info) {
            info.inputType = android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            info.imeOptions = android.view.inputmethod.EditorInfo.IME_ACTION_DONE |
                android.view.inputmethod.EditorInfo.IME_FLAG_NO_EXTRACT_UI | android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN |
                android.view.inputmethod.EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING;
            final int generation = textGeneration;
            return new android.view.inputmethod.BaseInputConnection(this, true) {
                @Override public boolean commitText(CharSequence text, int newCursorPosition) {
                    if (generation != textGeneration) return true;
                    // TODO(P6) rebind: retained Crashday native action mapping.
                    nativeText(text.toString());
                    return true;
                }

                @Override public boolean deleteSurroundingText(int before, int after) {
                    if (generation != textGeneration) return true;
                    if (before == 0 && after == 0) return true;
                    // shortcut: only one Backspace, extend after native range deletion is verified.
                    if (before != 1 || after != 0) return false;
                    // TODO(P6) rebind: retained Crashday native action mapping.
                    nativeDelete();
                    return true;
                }

                @Override public boolean sendKeyEvent(android.view.KeyEvent event) {
                    if (generation != textGeneration) return true;
                    int code = event.getKeyCode();
                    if (code == KeyEvent.KEYCODE_DEL) {
                        // TODO(P6) rebind: retained Crashday native action mapping.
                        if (event.getAction() == KeyEvent.ACTION_DOWN) nativeDelete();
                        return true;
                    }
                    if (code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_DPAD_CENTER) {
                        // TODO(P6) rebind: retained Crashday native action mapping.
                        nativeKey(13, event.getAction() == KeyEvent.ACTION_DOWN);
                        return true;
                    }
                    if (code == KeyEvent.KEYCODE_BACK) {
                        if (event.getAction() == KeyEvent.ACTION_UP) back();
                        return true;
                    }
                    return super.sendKeyEvent(event);
                }
            };
        }
    }

    private static int virtualKey(int code) {
        if (code == KeyEvent.KEYCODE_ESCAPE) return 27;
        if (code == KeyEvent.KEYCODE_DPAD_LEFT) return 37;
        if (code == KeyEvent.KEYCODE_DPAD_UP) return 38;
        if (code == KeyEvent.KEYCODE_DPAD_RIGHT) return 39;
        if (code == KeyEvent.KEYCODE_DPAD_DOWN) return 40;
        if (code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_DPAD_CENTER) return 13;
        if (code == KeyEvent.KEYCODE_SPACE) return 32;
        if (code == KeyEvent.KEYCODE_TAB) return 9;
        if (code == KeyEvent.KEYCODE_DEL) return 8;
        if (code >= KeyEvent.KEYCODE_F1 && code <= KeyEvent.KEYCODE_F12) return 0x70 + code - KeyEvent.KEYCODE_F1;
        if (code >= KeyEvent.KEYCODE_NUMPAD_0 && code <= KeyEvent.KEYCODE_NUMPAD_9) return 0x60 + code - KeyEvent.KEYCODE_NUMPAD_0;
        switch (code) {
            case KeyEvent.KEYCODE_SHIFT_LEFT: return 0xA0;
            case KeyEvent.KEYCODE_SHIFT_RIGHT: return 0xA1;
            case KeyEvent.KEYCODE_CTRL_LEFT: return 0xA2;
            case KeyEvent.KEYCODE_CTRL_RIGHT: return 0xA3;
            case KeyEvent.KEYCODE_ALT_LEFT: return 0xA4;
            case KeyEvent.KEYCODE_ALT_RIGHT: return 0xA5;
            case KeyEvent.KEYCODE_CAPS_LOCK: return 0x14;
            case KeyEvent.KEYCODE_NUM_LOCK: return 0x90;
            case KeyEvent.KEYCODE_SCROLL_LOCK: return 0x91;
            case KeyEvent.KEYCODE_SYSRQ: return 0x2C;
            case KeyEvent.KEYCODE_BREAK: return 0x13;
            case KeyEvent.KEYCODE_PAGE_UP: return 0x21;
            case KeyEvent.KEYCODE_PAGE_DOWN: return 0x22;
            case KeyEvent.KEYCODE_MOVE_HOME: return 0x24;
            case KeyEvent.KEYCODE_MOVE_END: return 0x23;
            case KeyEvent.KEYCODE_INSERT: return 0x2D;
            case KeyEvent.KEYCODE_FORWARD_DEL: return 0x2E;
            case KeyEvent.KEYCODE_MINUS: return 0xBD;
            case KeyEvent.KEYCODE_EQUALS: return 0xBB;
            case KeyEvent.KEYCODE_LEFT_BRACKET: return 0xDB;
            case KeyEvent.KEYCODE_RIGHT_BRACKET: return 0xDD;
            case KeyEvent.KEYCODE_BACKSLASH: return 0xDC;
            case KeyEvent.KEYCODE_SEMICOLON: return 0xBA;
            case KeyEvent.KEYCODE_APOSTROPHE: return 0xDE;
            case KeyEvent.KEYCODE_GRAVE: return 0xC0;
            case KeyEvent.KEYCODE_COMMA: return 0xBC;
            case KeyEvent.KEYCODE_PERIOD: return 0xBE;
            case KeyEvent.KEYCODE_SLASH: return 0xBF;
            case KeyEvent.KEYCODE_NUMPAD_MULTIPLY: return 0x6A;
            case KeyEvent.KEYCODE_NUMPAD_ADD: return 0x6B;
            case KeyEvent.KEYCODE_NUMPAD_SUBTRACT: return 0x6D;
            case KeyEvent.KEYCODE_NUMPAD_DOT: case KeyEvent.KEYCODE_NUMPAD_COMMA: return 0x6E;
            case KeyEvent.KEYCODE_NUMPAD_DIVIDE: return 0x6F;
            case KeyEvent.KEYCODE_NUMPAD_ENTER: return 0x0C;
            case KeyEvent.KEYCODE_NUMPAD_EQUALS: return 0xBB;
            default: break;
        }
        if (code >= KeyEvent.KEYCODE_A && code <= KeyEvent.KEYCODE_Z) return 'A' + code - KeyEvent.KEYCODE_A;
        if (code >= KeyEvent.KEYCODE_0 && code <= KeyEvent.KEYCODE_9) return '0' + code - KeyEvent.KEYCODE_0;
        return 0;
    }
}
