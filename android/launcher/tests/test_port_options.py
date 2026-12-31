"""Exercise launcher option dependencies and the stock FPS card on the JVM."""
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from test_group_ui import method


def check(root, folder):
    android = root.parent
    app = android / "app/src/org/splitsecond/port"
    base = root / "android/src/port/launcher"
    module = importlib.util.spec_from_file_location("launcher", root / "tools/launcher.py")
    launcher = importlib.util.module_from_spec(module)
    module.loader.exec_module(launcher)
    with tempfile.TemporaryDirectory(prefix="port-spec-", dir=folder) as temp:
        built = launcher.prepare(android / "port.json", android / "app/AndroidManifest.xml", Path(temp))
        spec = json.loads((Path(built["assets"]) / "launcher/port.json").read_text(encoding="utf-8"))
    assert spec["app"]["hooks"] == "org.splitsecond.port.LauncherHooks"
    assert spec["app"]["performanceHud"]
    assert [o for o in spec["options"] if o["key"] == "fps_counter"] == [launcher.FPS_COUNTER]
    options = {o["key"]: o for o in spec["options"]}
    online = {k for k, v in options.items() if v.get("section") == "online"}
    assert online == {"online", "online_name", "online_relay", "online_server"}
    assert options["online"]["default"] is False
    for key in online:
        option = options[key]
        assert set(option["hint"]) == set(option["title"]) == set("en ru de pl fr it es tr hu pt cs".split())
        for hint in option["hint"].values():
            assert hint.strip() and not re.search(r"restart|перезапуск|перезапуст|neu start|redémarr|riavvi|reinici", hint, re.I)
    levels = options["graphics_quality"]["choices"]
    assert [row["value"] for row in levels] == ["0", "1", "2", "3"]
    for row in levels:
        assert set(row["hint"]) == set(row["title"]) == set("en ru de pl fr it es".split())

    hooks = (app / "LauncherHooks.java").read_text(encoding="utf-8")
    visible = method(hooks, "@Override public boolean optionVisible(").replace("@Override ", "")
    activity = (base / "LauncherActivity.java").read_text(encoding="utf-8")
    parts_need = method((base / "Spec.java").read_text(encoding="utf-8"), "boolean partsNeed(")
    part_enabled = method((base / "Launch.java").read_text(encoding="utf-8"), "static boolean partEnabled(")
    rows = method(activity, "private void refreshOptions(")
    defaults = (base / "PortHooks.java").read_text(encoding="utf-8")
    default_hud = re.search(r'default boolean performanceHudLast\(\).*', defaults).group()
    port_hud = re.search(r'@Override public boolean performanceHudLast\(\).*', hooks).group()
    hud = rows[rows.index('if (spec.performanceHud &&'):rows.index('else if ("bool".equals(o.type))')]
    assert "!hooks.optionVisible(this, o.key)" in rows and "hooks.compactChoices(o.sectionId)" in rows
    assert "choiceDialog(title, compact ? hint" in rows and "setSingleChoiceItems" in rows
    assert "setCustomTitle" in method((base / "Ui.java").read_text(encoding="utf-8"), "AlertDialog.Builder choiceDialog(")
    toggles = rows.split('else if ("bool".equals(o.type)) {', 1)[1]
    callback = toggles.split("on -> {", 1)[1].split("}));", 1)[0]
    program = """
import java.util.*;
class Context {}
class OptionCheck extends Context {
    static Map<String,String> prefs = new HashMap<>();
    static class PortOptions {
        static String value(Context c, String key) { return prefs.getOrDefault(key, "0"); }
    }
    static class State {
        static int CHOICES;
        static void update(Context c, int source, java.util.function.Consumer<Properties> fn) {}
        static boolean put(Context c, int source, String key, String value) {
            prefs.put(key, value);
            return true;
        }
    }
    static class Texts {
        static int OPTIONS=1, RENDERER=2, TEXTURES=3, PLAY=4, E_SAVE_OPTION=5;
        static int HUD_SETTINGS=6;
        static String t(Context c, int msg) { return msg==HUD_SETTINGS ? "settings" : ""; }
        static String of(Context c, String title) { return title; }
    }
    static class Spec {
        static class Part { String enabledOption=""; }
        static class Distribution { List<Part> parts = new ArrayList<>(); }
        List<Distribution> distributions = new ArrayList<>();
        /* PARTS_NEED */
        boolean performanceHud = true;
        boolean modesNeed(String key) { return false; }
    }
    Spec spec = new Spec();
    static class Option { String key="online", title="FPS"; }
    interface PortHooks { /* DEFAULT_HUD */ }
    static class LauncherHooks implements PortHooks { /* PORT_HUD */ }
    static class HudField {
        static String KEY="mask";
        static int mask(Properties p, String value) { return 0; }
    }
    static class Launch {
        static String option(Context c, Option o) { return "0"; }
        static String option(Context c, String key) { return PortOptions.value(c, key); }
        /* PART_ENABLED */
    }
    static class LinearLayout extends ArrayList<Object> { void addView(Object v) { add(v); } }
    static class Ui {
        static int SECONDARY;
        LinearLayout card(LinearLayout parent) {
            LinearLayout content = new LinearLayout();
            parent.addView(content);
            return content;
        }
        String toggle(String t, String hint, boolean on, java.util.function.Consumer<Boolean> action){ return t; }
        String button(String t, int style, Runnable action) { return t; }
        String buttons(String button) { return button; }
    }
    void hudSettings(String value) {}
    void layout(PortHooks hooks, String expected) {
        Ui ui = new Ui();
        LinearLayout options = new LinearLayout(), card = ui.card(options);
        Option o = new Option();
        o.key = "fps_counter";
        String key = o.key, value = Launch.option(this, o);
        // The generated option sorts ahead of the game's named sections.
        /* HUD_BRANCH */
        card.addView("first");
        card.addView("last");
        assert expected.equals(options.toString()) : options;
    }
    Option o = new Option();
    static String[] fields = {"online_name", "online_relay", "online_server"};
    void note(int section, String text, boolean error) { throw new AssertionError(); }
    int redraws, scans;
    void rescanFiles() { scans++; }
    void refresh(int... sections) {
        assert sections.length == 1 && sections[0] == Texts.OPTIONS;
        redraws++;
        check("1".equals(prefs.get("online")));
    }
    /* VISIBILITY */
    void toggle(boolean on) {
        String key = o.key;
        /* CALLBACK */
    }
    void check(boolean on) {
        assert optionVisible(this, "online");
        for (String key : fields) assert optionVisible(this, key) == on : key;
    }
    public static void main(String[] args) {
        OptionCheck view = new OptionCheck();
        view.layout(new PortHooks(){}, "[[FPS, settings, first, last]]");
        view.layout(new LauncherHooks(), "[[first, last], [FPS, settings]]");
        view.spec.performanceHud = false;
        view.layout(new LauncherHooks(), "[[first, last]]");
        System.out.println("PASS stock FPS toggle and settings after Split/Second options, default order, HUD disabled");
        view.check(false);
        view.toggle(true);
        assert view.redraws == 1;
        prefs.put("online_name","Racer 1");
        prefs.put("online_server","test.invalid");
        prefs.put("online_relay","always");
        Map<String,String> saved = new HashMap<>(prefs);
        view.toggle(false);
        assert view.redraws == 2;
        OptionCheck reopened = new OptionCheck();
        reopened.check(false);
        reopened.toggle(true);
        assert reopened.redraws == 1 && prefs.equals(saved);
        new OptionCheck().check(true);
        assert !reopened.optionVisible(reopened, "shadow_distance");
        prefs.put("graphics_quality","1");
        assert reopened.optionVisible(reopened, "shadow_distance");
        System.out.println("PASS online visibility, toggle refresh, saved values, reopen and shadow settings");
        assert view.scans==0 && reopened.scans==0 : "unrelated switches do not rescan";
        Spec.Distribution game = new Spec.Distribution();
        Spec.Part base = new Spec.Part(), addon = new Spec.Part();
        addon.enabledOption = "dlc";
        game.parts.add(base);
        game.parts.add(addon);
        view.spec.distributions.add(game);
        assert Launch.partEnabled(view, base) && !Launch.partEnabled(view, addon);
        view.o.key = "dlc";
        view.toggle(true);
        assert view.scans==1 && Launch.partEnabled(view, addon);
        view.toggle(false);
        assert view.scans==2 && !Launch.partEnabled(view, addon) && Launch.partEnabled(view, base);
        view.o.key = "online";
        view.toggle(false);
        assert view.scans==2;
        System.out.println("PASS optional game data switches, rescan on change and unconditional base part");
    }
}
"""
    java = Path(os.environ["JAVA_HOME"]) / "bin"
    with tempfile.TemporaryDirectory(prefix="port-options-", dir=folder) as temp:
        path = Path(temp) / "OptionCheck.java"
        program = program.replace("/* DEFAULT_HUD */", default_hud).replace("/* PORT_HUD */", port_hud)
        program = program.replace("/* HUD_BRANCH */", hud)
        program = program.replace("/* PARTS_NEED */", parts_need).replace("/* PART_ENABLED */", part_enabled)
        path.write_text(program.replace("/* VISIBILITY */", visible).replace("/* CALLBACK */", callback), encoding="utf-8")
        subprocess.run([java / "javac.exe", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8", str(path)], check=True)
        subprocess.run([java / "java.exe", "-ea", "-cp", temp, "OptionCheck"], check=True)
    offer_checks(root, folder)

def offer_checks(root, folder):
    """Picking a value the game asks about (PortHooks.optionOffer): saved first, then the question;
    accept stores every value of the offer like a manual change, decline nothing, and a hook without
    an offer behaves as before. Runs the launcher's real selectOption and showOffer on the JVM."""
    activity = (root / "android/src/port/launcher/LauncherActivity.java").read_text(encoding="utf-8")
    defaults = (root / "android/src/port/launcher/PortHooks.java").read_text(encoding="utf-8")
    program = """
import java.util.*;
class Context {}
class Spec {
    static class Option { String key = "graphics_quality", title = "Quality"; boolean rendererSetting; }
    static Spec get(Context context) { return new Spec(); }
    Spec.Option option(String key) { Spec.Option found = new Spec.Option(); found.key = key; return found; }
}
class State {
    static int CHOICES = 1;
    static Map<String, String> saved = new LinkedHashMap<>();
    static boolean put(Context context, int source, String key, String value) {
        if (value == null) saved.remove(key); else saved.put(key, value);
        return true;
    }
}
class Launch { static String choiceKey(Spec.Option option) { return "option." + option.key; } }
class Texts {
    static int OPTIONS = 2, RENDERER = 3, CONTINUE = 4, CANCEL = 5, OK = 6, E_SAVE_OPTION = 7;
    static String t(Context context, int id) { return "text" + id; }
    static String of(Context context, Object value) { return String.valueOf(value); }
}
interface PortHooks {
    default void applyOption(Context context, String key, String value) throws java.io.IOException { }
    default String optionProblem(Context context, String key, String value) { return null; }
    default CharSequence optionWarning(Context context, String key, String value) { return null; }
    /* OFFER_DEFAULTS */
    /* OFFER_CLASS */
}
class Ui {
    interface Click { void click(Object dialog, int which); }
    static class Builder {
        String title, message, accept, decline;
        Click positive, negative;
        Builder setTitle(String value) { title = value; return this; }
        Builder setMessage(CharSequence value) { message = String.valueOf(value); return this; }
        Builder setPositiveButton(String value, Click listener) { accept = value; positive = listener; return this; }
        Builder setNegativeButton(String value, Click listener) { decline = value; negative = listener; return this; }
    }
    Builder shown;
    Builder dialog() { return new Builder(); }
    void show(Builder builder) { OfferCheck.log.add("show"); shown = builder; }
}
class OfferingHooks implements PortHooks {
    PortHooks.Offer offer;
    final Map<String, String> applied = new LinkedHashMap<>();
    public void applyOption(Context context, String key, String value) {
        applied.put(key, value);
        OfferCheck.log.add("apply " + key + "=" + value);
    }
    public PortHooks.Offer optionOffer(Context context, String key, String value) { return offer; }
}
public class OfferCheck extends Context {
    static final List<String> log = new ArrayList<>();
    PortHooks hooks = new OfferingHooks();
    Ui ui = new Ui();
    int refreshed, scans;
    void note(int section, String text, boolean error) { throw new AssertionError(section + " " + text); }
    void rescanFiles() { scans++; log.add("scan"); }
    void refresh(int... sections) { refreshed++; log.add("refresh"); }
    boolean isFinishing() { return false; }
    boolean isDestroyed() { return false; }
    /* SELECT_OPTION */
    /* SHOW_OFFER */
    public static void main(String[] args) {
        Map<String, String> values = new LinkedHashMap<>();
        values.put("graphics_quality", "2");
        values.put("render_scale", "100");
        OfferingHooks game = new OfferingHooks();
        game.offer = new PortHooks.Offer("Very high quality", "Only twice as many pixels.",
            "Switch", "Keep", values, "notice.graphics_very_high");
        OfferCheck host = new OfferCheck();
        host.hooks = game;
        host.selectOption(new Spec.Option(), "3");
        assert game.applied.size() == 1 && "3".equals(game.applied.get("graphics_quality")) : game.applied;
        assert "3".equals(State.saved.get("option.graphics_quality")) : State.saved;
        assert "1".equals(State.saved.get("notice.graphics_very_high")) : "the seen key is written when shown";
        int applied = log.indexOf("apply graphics_quality=3");
        assert applied >= 0 && applied < log.indexOf("show") : log;
        assert "Switch".equals(host.ui.shown.accept) && "Keep".equals(host.ui.shown.decline) : host.ui.shown.title;
        host.ui.shown.positive.click(null, 0);
        assert "2".equals(game.applied.get("graphics_quality")) && "100".equals(game.applied.get("render_scale")) : game.applied;
        assert "2".equals(State.saved.get("option.graphics_quality")) && "100".equals(State.saved.get("option.render_scale")) : State.saved;
        assert host.refreshed == 2 && host.scans == 2 : host.refreshed;
        Map<String, String> saved = new LinkedHashMap<>(State.saved), kept = new LinkedHashMap<>(game.applied);
        /* Decline and Back: the negative button has no listener, only the dialog closes. */
        assert host.ui.shown.negative == null;
        assert saved.equals(State.saved) && kept.equals(game.applied) : "decline stores nothing";
        OfferCheck plain = new OfferCheck();
        plain.hooks = new OfferingHooks();
        plain.selectOption(new Spec.Option(), "3");
        assert plain.ui.shown == null : "no offer, no question";
        assert "3".equals(State.saved.get("option.graphics_quality")) && State.saved.size() == 3 : State.saved;
        assert plain.refreshed == 1 && plain.scans == 1;
        System.out.println("PASS offer on picking: saved first, accept stores every value, decline nothing, default quiet");
    }
}
"""
    program = program.replace("/* OFFER_DEFAULTS */", "    "
        + re.search(r"default Offer optionOffer\(Context context, String key, String value\) \{ return null; \}", defaults).group()
        + "\n    " + re.search(r"default Offer openOffer\(Context context\) \{ return null; \}", defaults).group())
    program = program.replace("/* OFFER_CLASS */", method(defaults, "final class Offer"))
    program = program.replace("/* SELECT_OPTION */", method(activity, "private void selectOption("))
    program = program.replace("/* SHOW_OFFER */", method(activity, "private void showOffer("))
    java = Path(os.environ["JAVA_HOME"]) / "bin"
    with tempfile.TemporaryDirectory(prefix="port-offer-", dir=folder) as temp:
        path = Path(temp) / "OfferCheck.java"
        path.write_text(program, encoding="utf-8")
        subprocess.run([java / "javac.exe", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8", str(path)], check=True)
        subprocess.run([java / "java.exe", "-ea", "-cp", temp, "OfferCheck"], check=True)


if __name__ == "__main__":
    check(Path(__file__).resolve().parents[1], None)
