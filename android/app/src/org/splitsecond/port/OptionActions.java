package org.splitsecond.port;

import org.splitsecond.port.launcher.PortOptions;

/** What a row of the option table (port.json) does in the running game: the present value, one step, an absolute
 *  position, an action. Used by the pages inside the game's menus (GamePages). */
final class OptionActions {
    private final GameActivity activity;
    OptionActions(GameActivity activity) { this.activity = activity; }

    /** The value as the table writes it; null for an action. */
    String raw(PortOptions.Row row) {
        switch (row.key) {
            case "control_layout": return Integer.toString(activity.controlLayout);
            case "immersive_steering": return Integer.toString(activity.drivingControls.hasTiltSensor() ? activity.immersiveSteering : DrivingControls.IMMERSIVE_EDGES);
            case "level_horizon": return activity.levelHorizon ? "1" : "0";
            case "brake_help": return Integer.toString(activity.brakeHelp);
            case "steering_mode": return Integer.toString(activity.steeringMode);
            case "tilt_sensitivity": return Integer.toString(activity.steeringSensitivity);
            case "turn_sensitivity": return Integer.toString(activity.turnSensitivity);
            case "instant_steering": return activity.instantSteering ? "1" : "0";
            case "driving_enabled": return activity.drivingControls.isEnabled() ? "1" : "0";
            case "power_icon_tap": return activity.drivingControls.powerIconTap() ? "1" : "0";
            case "controller_vibration": return activity.controllerVibration ? "1" : "0";
            case "device_vibration": return activity.deviceVibration ? "1" : "0";
            case "game_language": return activity.language;
            case "graphics_quality": return Integer.toString(activity.graphicsQuality);
            case "aspect": return LauncherHooks.ASPECTS[activity.aspectMode];
            case "fps_limit": return Integer.toString(activity.nextFpsLimit());
            case "parallel_threads": return activity.parallelThreads() ? "1" : "0";
            case "skip_intro": return activity.skipsIntro() ? "1" : "0";
            default: return PortOptions.value(activity, row.key);
        }
    }
    String shown(PortOptions.Row row) {
        if ("tilt_sensitivity".equals(row.key)) return activity.sensitivityName();
        String value = raw(row);
        if ("immersive_steering".equals(row.key) && !activity.drivingControls.hasTiltSensor())
            return row.shown(value) + " (" + activity.tr("no tilt sensor", "нет датчика наклона") + ")";
        return value == null ? "" : row.shown(value);
    }
    /** Rows that do nothing with the present layout of the race controls are left out. */
    boolean wanted(PortOptions.Row row) {
        boolean immersive = activity.controlLayout == DrivingControls.IMMERSIVE;
        boolean classic = activity.controlLayout == DrivingControls.CLASSIC;
        boolean tilt = immersive && activity.immersiveSteering == DrivingControls.IMMERSIVE_TILT && activity.drivingControls.hasTiltSensor();
        switch (row.key) {
            case "immersive_steering": return immersive;
            case "brake_help": return !classic;
            case "shadow_softness": case "shadow_distance": return activity.graphicsQuality != 0;
            case "level_horizon": return tilt;
            case "tilt_sensitivity": case "tilt_dead_zone": return tilt || classic;
            case "driving_enabled": case "power_icon_tap": return !immersive;
            case "steering_mode": case "tilt_calibrate": case "steering_dead_zone": case "edit_driving_buttons":
            case "gas_cruise": return classic;
            case "instant_steering": return !tilt;
            default: return true;
        }
    }
    int count(PortOptions.Row row) {
        if ("fps_limit".equals(row.key)) return Fps120.count(activity);
        return "range".equals(row.type) ? (row.max - row.min) / row.step + 1 : "bool".equals(row.type) ? 2 : row.values.length;
    }
    int position(PortOptions.Row row) {
        String value = raw(row);
        if (value == null) return 0;
        if ("bool".equals(row.type)) return "1".equals(value) ? 1 : 0;
        if ("range".equals(row.type)) {
            try { return Math.max(0, Math.min(count(row) - 1, Math.round((Integer.parseInt(value) - row.min) / (float) row.step))); }
            catch (NumberFormatException e) { return 0; }
        }
        for (int i = 0; i < row.values.length; ++i) if (row.values[i].equals(value)) return i;
        return 0;
    }
    void change(PortOptions.Row row, int direction) {
        switch (row.key) {
            case "control_layout": activity.changeControlLayout(direction); break;
            case "immersive_steering": activity.changeImmersiveSteering(); break;
            case "level_horizon": activity.toggleLevelHorizon(); break;
            case "brake_help": activity.changeBrakeHelp(direction); break;
            case "steering_mode": activity.changeSteeringMode(direction); break;
            case "tilt_sensitivity": activity.changeSensitivity(direction); break;
            case "turn_sensitivity": activity.changeTurnSensitivity(direction); break;
            case "instant_steering": activity.toggleInstantSteering(); break;
            case "driving_enabled": activity.toggleDriving(); break;
            case "power_icon_tap": activity.togglePowerIconTap(); break;
            case "controller_vibration": activity.toggleControllerVibration(); break;
            case "device_vibration": activity.toggleDeviceVibration(); break;
            case "steering_dead_zone": activity.drivingControls.changeDeadZone(false, direction); break;
            case "tilt_dead_zone": activity.drivingControls.changeDeadZone(true, direction); break;
            case "game_language": activity.changeLanguage(direction); break;
            case "skip_intro": activity.toggleSkipIntro(); break;
            case "parallel_threads": activity.toggleParallelThreads(); break;
            case "fps_limit": activity.changeFpsLimit(direction); break;
            /* GameActivity keeps these two for its next start; the launcher's table has to agree. */
            case "graphics_quality":
                activity.changeGraphicsQuality(direction); store(row.key, Integer.toString(activity.graphicsQuality));
                /* Level 3 only doubles the picture: the pages ask whether to go back to High. */
                if (activity.graphicsQuality == 3) activity.offerQualityNotice(); break;
            case "aspect": activity.changeAspect(direction); store(row.key, LauncherHooks.ASPECTS[activity.aspectMode]); break;
            case "power_cheat": case "game_speed": case "ai_full_power_bar": case "unlock_all_content":
                store(row.key, row.next(PortOptions.value(activity, row.key), direction));
                activity.applyCheats(); break;
            case "slow_motion_60": store(row.key, row.next(PortOptions.value(activity, row.key), direction)); GameActivity.nativeSlowMotion60("1".equals(PortOptions.value(activity, row.key))); break;
            case "anisotropy":
            case "aa": case "sharpen":
            case "motion_blur": case "vignette": case "screen_gradient": case "lens_flare": case "explosion_shake":
                store(row.key, row.next(PortOptions.value(activity, row.key), direction)); activity.applyPictureOption(row.key); break;
            case "render_scale": store(row.key, row.next(PortOptions.value(activity, row.key), direction)); GameActivity.nativeRenderScale(activity.percent(row.key)); break;
            case "field_of_view": store(row.key, row.next(PortOptions.value(activity, row.key), direction)); activity.applyFieldOfView(); break;
            default: if (!"action".equals(row.type)) store(row.key, row.next(PortOptions.value(activity, row.key), direction)); break;
        }
    }
    /** The change methods know steps only: as many as it takes, a range never runs over its end. */
    void moveTo(PortOptions.Row row, int target) {
        target = Math.max(0, Math.min(count(row) - 1, target));
        for (int guard = count(row), at; guard > 0 && (at = position(row)) != target; --guard) {
            change(row, target > at ? 1 : -1);
            if (position(row) == at) return;
        }
    }
    void activate(PortOptions.Row row) {
        if ("text".equals(row.type)) {
            android.widget.EditText field = new android.widget.EditText(activity);
            field.setSingleLine(true); field.setText(raw(row));
            field.setInputType(android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
            android.app.AlertDialog prompt = new android.app.AlertDialog.Builder(activity).setTitle(row.title).setMessage(row.hint).setView(field)
                .setPositiveButton(android.R.string.ok, null).setNegativeButton(android.R.string.cancel, null).show();
            prompt.getButton(android.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
                String value = field.getText().toString().trim();
                if (!PortOptions.validText(row.key, value)) { field.setError(row.hint); return; }
                store(row.key, value); activity.refreshOnlineOptions(); prompt.dismiss();
            });
            return;
        }

        switch (row.key) {
            case "tilt_calibrate": activity.calibrateTilt(); break;
            case "edit_driving_buttons": activity.openTouchEditor(); break;
            default: break;
        }
    }
    private void store(String key, String value) {
        if (!LauncherHooks.store(activity, key, value))
            android.widget.Toast.makeText(activity, activity.tr("Could not save settings", "Не удалось сохранить настройки"), android.widget.Toast.LENGTH_LONG).show();
    }
}
