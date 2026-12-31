package org.splitsecond.port;

import android.app.*;
import android.content.*;
import android.widget.*;
import java.io.*;
import java.nio.file.*;
import java.util.*;
import org.splitsecond.port.launcher.*;

public final class LauncherHooks implements PortHooks {
    /** The values of the option "aspect" in the order of GameActivity's aspectMode. */
    static final String[] ASPECTS = {"device", "16:9", "5:4"};
    @Override public void migrate(Context context) {
        Map<String,String> previous = new HashMap<>();
        File legacy = new File(android.os.Environment.getExternalStorageDirectory(), "SplitSecond/game");
        if (new File(legacy, "ssversion.ini").isFile() && new File(legacy, "data/resident.ark").isFile())
            previous.put("part.splitsecond.game", legacy.getPath());
        /* Chosen in the game by an earlier version, now options of the launcher too. */
        SharedPreferences game = context.getSharedPreferences("port", Context.MODE_PRIVATE);
        if (game.contains("graphicsQuality")) previous.put("option.graphics_quality", Integer.toString(game.getInt("graphicsQuality", 0)));
        if (game.contains("aspectMode")) previous.put("option.aspect", ASPECTS[Math.max(0, Math.min(2, game.getInt("aspectMode", 0)))]);
        Launch.adopt(context, previous);
        if (org.splitsecond.port.launcher.GameOptions.retire(context).contains("option.guest_one_core"))
            new File(ProfileStorage.profile(context), "guest-one-core").delete();
    }
    @Override public boolean optionVisible(Context context, String key) {
        if ("online_name".equals(key) || "online_relay".equals(key) || "online_server".equals(key))
            return "1".equals(PortOptions.value(context, "online"));
        return !("shadow_softness".equals(key) || "shadow_distance".equals(key))
            || !"0".equals(PortOptions.value(context, "graphics_quality"));
    }
    @Override public boolean compactChoices(String section) { return "picture".equals(section); }
    @Override public boolean performanceHudLast() { return true; }
    @Override public boolean optionChoiceVisible(Context context, String key, String value) {
        if (!"fps_limit".equals(key)) return true;
        float fps = Float.parseFloat(value);
        return Fps120.effective(context, fps) == fps;
    }
    /** The resolution as the game will show it (ss_scene.c, display.c): "1936 x 864 (80 %)". */
    @Override public String optionTitle(Context context, String key, String value, String title) {
        if (!"render_scale".equals(key) || !value.matches("\\d+")) return title;
        android.util.DisplayMetrics screen = new android.util.DisplayMetrics();
        ((android.view.WindowManager)context.getSystemService(Context.WINDOW_SERVICE)).getDefaultDisplay().getRealMetrics(screen);
        int w = Math.max(screen.widthPixels, screen.heightPixels), h = Math.min(screen.widthPixels, screen.heightPixels);
        String aspect = PortOptions.value(context, "aspect");
        int across = "16:9".equals(aspect) ? 16 : "5:4".equals(aspect) ? 5 : 0, down = across == 16 ? 9 : 4;
        if (across > 0 && w * down > h * across) w = h * across / down;
        else if (across > 0) h = w * down / across;
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        ((ActivityManager)context.getSystemService(Context.ACTIVITY_SERVICE)).getMemoryInfo(memory);
        if (memory.totalMem < 4L << 30 && h > 600) { w = (int)(w * 600.0 / h + 4) / 8 * 8; h = 600; }
        int percent = Integer.parseInt(value), lines = Math.max(360, (h * percent + 50) / 100);
        if (lines < h) { lines &= ~7; w = (int)((double)w * lines / h + 4) / 8 * 8; } else lines = h;
        return w + " x " + lines + " (" + percent + " %)";
    }
    @Override public String optionProblem(Context context, String key, String value) {
        if (PortOptions.validText(key, value)) return null;
        return PortOptions.launcherHint(context, key);
    }
    @Override public void applyOption(Context context, String key, String value) throws IOException {
        String flag = null;
        if ("audio_output".equals(key) && ("stereo".equals(value) || "surround".equals(value) || "legacy".equals(value))) flag = "audio-output";
        if ("audio_profile".equals(key) && ("auto".equals(value) || "full".equals(value) || "light".equals(value))) flag = "audio-profile";
        if ("fmod_no_reverb".equals(key) && ("0".equals(value) || "1".equals(value))) flag = "fmod-no-reverb";
        if ("fmod_max_channels".equals(key) && ("24".equals(value) || "16".equals(value))) flag = "fmod-max-channels";
        if (flag != null) {
            File directory = ProfileStorage.profile(context);
            if (!directory.isDirectory() && !directory.mkdirs()) throw new IOException("Cannot create settings directory");
            Files.write(new File(directory, flag).toPath(), (value + "\n").getBytes(java.nio.charset.StandardCharsets.US_ASCII));
        }
    }
    /** A setting changed inside the game: stored for the launcher and ready for the next start, which may be the
     *  game's own restart and then does not come through prepare(). */
    static boolean store(Context context, String key, String value) {
        if (!PortOptions.set(context, key, value)) return false;
        try {
            new LauncherHooks().applyOption(context, key, value);
            return true;
        } catch (IOException error) { android.util.Log.e("SplitSecond", "Setting not written: " + key, error); return false; }
    }
    /** The question about level 3 (GraphicsNotice): High instead and, when it is not 100 yet, the
     *  render scale as well; the answer goes through the same functions as a manual change. once:
     *  only while the player has not seen it anywhere yet (the launcher's question at its opening). */
    @Override public PortHooks.Offer optionOffer(Context context, String key, String value) {
        return "graphics_quality".equals(key) ? qualityOffer(context, value, false) : null;
    }
    @Override public PortHooks.Offer openOffer(Context context) {
        return qualityOffer(context, PortOptions.value(context, "graphics_quality"), true);
    }
    private static PortHooks.Offer qualityOffer(Context context, String quality, boolean once) {
        if (!GraphicsNotice.due(quality, once ? GameOptions.read(context, GraphicsNotice.SEEN) : null)) return null;
        Map<String, String> values = GraphicsNotice.offer(quality, PortOptions.value(context, "render_scale"));
        if (values == null) return null;
        /* The launcher's language, as one of GraphicsNotice's codes (GameOptions.text picks by it). */
        String language = GameOptions.text(context, "en", "ru", "de", "pl", "fr", "it", "es");
        return new PortHooks.Offer(GraphicsNotice.title(language), GraphicsNotice.message(language, values.containsKey("render_scale")),
            GraphicsNotice.accept(language), GraphicsNotice.decline(language), values, GraphicsNotice.SEEN);
    }
    @Override public File textureCacheRoot(Context context, String distribution, File game) {
        String identity;
        try { identity = game.getCanonicalPath(); } catch (IOException error) { identity = game.getAbsolutePath(); }
        File cache = new File(ProfileStorage.profile(context), "texture-caches/" +
            UUID.nameUUIDFromBytes(identity.getBytes(java.nio.charset.StandardCharsets.UTF_8)));
        return cache;
    }
    @Override public File textureCacheReadRoot(Context context, String distribution, File game, File cache) {
        return SplitSecondTextureBackend.readCache(game, cache);
    }
    private static boolean same(File a, File b) {
        try { return a != null && b != null && a.getCanonicalFile().equals(b.getCanonicalFile()); }
        catch (IOException error) { return false; }
    }
    private static boolean mounted(Context context, String distribution, String part, File folder) {
        return Launch.mounted(context, distribution, part) && same(folder, Launch.folder(context, distribution, part));
    }
    @Override public String installationProblem(Context context, String distribution, String part, File folder) {
        return installationProblem(context, distribution, part, folder, Collections.emptyMap());
    }
    @Override public String installationProblem(Context context, String distribution, String part, File folder, Map<String,File> planned) {
        File game = planned.get("game");
        if (game == null) game = "game".equals(part) ? folder : Launch.folder(context, distribution, "game");
        return folderProblem(context, GameFolders.problem(game, ProfileStorage.profile(context),
            context.getFilesDir().getParentFile(), mounted(context, distribution, "game", game),
            new GameFolders.Addon(part, folder, mounted(context, distribution, part, folder), planned.containsKey(part))));
    }
    private static String folderProblem(Context context, String problem) {
        return problem == null ? null : GameFolders.translate(GameLanguage.resolve("system", Locale.forLanguageTag(Launch.language(context))), problem);
    }
    private static GameFolders.Addon addon(Context context, String distribution, String id) {
        if ("modes".equals(id) && !GameFolders.xboxModesEnabled(Launch.option(context, "xbox_modes_enabled")))
            return new GameFolders.Addon(id, null, false, false);
        return new GameFolders.Addon(id, Launch.folder(context, distribution, id),
            Launch.mounted(context, distribution, id), false);
    }
    static String launchProblem(Context context, String distribution, File game) {
        return folderProblem(context, GameFolders.problem(game, ProfileStorage.profile(context),
            context.getFilesDir().getParentFile(), Launch.mounted(context, distribution, "game"),
            addon(context, distribution, "quarry"), addon(context, distribution, "modes")));
    }
    @Override public void prepare(Context context, String distribution, Intent intent) {
        String problem = launchProblem(context, distribution, Launch.folder(context, distribution, "game"));
        if (problem != null) throw new IllegalStateException(problem);
        intent.putExtra("launcherFpsLimit", GameActivity.parseFps(Launch.option(context, "fps_limit")));
        intent.putExtra("graphicsQuality", Integer.parseInt(PortOptions.value(context, "graphics_quality")));
        intent.putExtra("aspectMode", Arrays.asList(ASPECTS).indexOf(PortOptions.value(context, "aspect")));
        /* Settings of earlier versions without an effect on the race: their stored values must not linger. */
        intent.putExtra("renderScale", 100).putExtra("upscaler", 0).putExtra("uiScale", 100);
        try {
            // Do not materialize defaults: retain auto profile and external test flags.
            for (String key : new String[]{"audio_output", "audio_profile", "fmod_no_reverb", "fmod_max_channels"}) {
                String value = Launch.savedOption(context, key);
                if (value != null) applyOption(context, key, value);
            }
        }
        catch (IOException error) { throw new IllegalStateException("Cannot prepare game settings", error); }
    }
    @Override public String logFile(Context context, String distribution) { return "/sdcard/SplitSecond/userdata/splitsecond.log"; }
}
