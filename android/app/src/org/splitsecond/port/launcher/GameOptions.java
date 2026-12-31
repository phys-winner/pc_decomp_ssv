package org.splitsecond.port.launcher;

import android.content.Context;

/** Share the game's language with the launcher using its atomic cross-process storage. */
public final class GameOptions {
    private static final String[] ORDER = {"en", "ru", "de", "pl", "fr", "it", "es"};
    /** A text of the port's own launcher rows in the launcher's language: English, Russian, German, Polish, French, Italian, Spanish. */
    public static String text(Context context, String... words) {
        org.json.JSONObject text = new org.json.JSONObject();
        try { for (int i = 0; i < words.length; ++i) text.put(ORDER[i], words[i]); } catch (org.json.JSONException impossible) { throw new IllegalStateException(impossible); }
        return Texts.of(context, text);
    }
    private GameOptions() { }
    public static boolean setLanguage(Context context, String value) {
        return State.put(context, State.CHOICES, "option.game_language", value);
    }
    /** A launcher option changed inside the game (port settings). */
    public static boolean set(Context context, String key, String value) {
        Spec.Option option = Spec.get(context).option(key);
        return State.put(context, State.CHOICES, option != null ? Launch.choiceKey(option) : "option." + key, value);
    }
    /** Stored choices this version no longer has (a renderer that is not offered, a removed option or value)
     *  go away once and silently; the option then has its default. Returns the keys taken away. */
    public static java.util.List<String> retire(Context context) {
        Spec spec = Spec.get(context);
        java.util.List<String> stale = new java.util.ArrayList<>();
        java.util.Properties saved = State.read(context, State.CHOICES);
        /* Two switches became one choice. */
        String speed = saved.containsKey("option.game_speed") || spec.option("game_speed") == null ? null
            : "1".equals(saved.getProperty("option.slow_motion")) ? "25" : "1".equals(saved.getProperty("option.fast_motion")) ? "160" : null;
        if (speed != null) State.put(context, State.CHOICES, "option.game_speed", speed);
        for (String key : saved.stringPropertyNames()) {
            String value = saved.getProperty(key);
            if (key.startsWith("renderer.") ? spec.mode(value) == null
                : key.startsWith("option.") && !known(spec.option(key.substring(7)), value)) stale.add(key);
        }
        if (!stale.isEmpty()) {
            State.update(context, State.CHOICES, values -> { for (String key : stale) values.remove(key); });
            android.util.Log.i("SplitSecond", "[options] no longer offered, default used: " + stale);
        }
        return stale;
    }
    private static boolean known(Spec.Option option, String value) {
        return option != null && (!"choice".equals(option.type) || option.choices.contains(value));
    }
    public static String language(Context context) {
        return State.read(context, State.CHOICES).getProperty("option.game_language", "system");
    }
    /** A choices key beyond the options, shared by the launcher's and the game's process (the
     *  once-marker of the graphics quality notice); null when it is not set. */
    public static String read(Context context, String key) {
        return State.read(context, State.CHOICES).getProperty(key, null);
    }
    public static boolean write(Context context, String key, String value) {
        return State.put(context, State.CHOICES, key, value);
    }
}
