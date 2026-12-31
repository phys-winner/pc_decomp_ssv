package org.splitsecond.port;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import org.splitsecond.port.launcher.PortOptions;

/** The port's pages inside the game's own menus: "Controls", "Port settings" and "Extras". The host draws them with the
 *  clips of the game's options screen (host/ss_ui_settings.inc); the rows come from the option table in port.json, in the
 *  language the game runs in. Here the table goes to the host as strings, and its events come back. */
final class GamePages {
    private static final int CONTROLS = 1, PORT = 2, EXTRAS = 3;
    private static final int BOOL = 0, VALUE = 1, ACTION = 2;
    private static final int STEP = 1, SET = 2, OPEN = 3, SHOW = 4;
    /** Order: LANGUAGES of the game without "system". */
    private static final String[] LANGUAGES = {"english", "russian", "german", "polish", "french", "italian", "spanish"}, CODES = {"en", "ru", "de", "pl", "fr", "it", "es"};
    private static final String[]
        TITLE = {"Port settings", "Настройки порта", "Port-Einstellungen", "Ustawienia portu", "Réglages du portage", "Impostazioni del port", "Ajustes del port"},
        ABOUT = {"Frame rate, graphics, sound quality, language of the game", "Частота кадров, графика, качество звука, язык игры",
            "Bildrate, Grafik, Tonqualität, Sprache des Spiels", "Płynność, grafika, jakość dźwięku, język gry",
            "Images par seconde, graphismes, qualité du son, langue du jeu", "Fotogrammi al secondo, grafica, qualità audio, lingua del gioco",
            "Fotogramas por segundo, gráficos, calidad del sonido, idioma del juego"},
        LATER = {"Works after the next start of the game.", "Подействует после перезапуска игры.", "Wirkt nach dem nächsten Start des Spiels.",
            "Zadziała po ponownym uruchomieniu gry.", "Prend effet au prochain lancement du jeu.", "Ha effetto dal prossimo avvio del gioco.",
            "Tendrá efecto al volver a iniciar el juego."},
        OPEN_TEXT = {"Open", "Открыть", "Öffnen", "Otwórz", "Ouvrir", "Apri", "Abrir"},
        APPLY = {"Apply", "Применить", "Übernehmen", "Zastosuj", "Appliquer", "Applica", "Aplicar"},
        EXTRAS_NAME = {"Cheats", "Читы", "Cheats", "Kody", "Triches", "Trucchi", "Trucos"},
        KEYS_NAME = {"Keys", "Клавиши", "Tasten", "Klawisze", "Touches", "Tasti", "Teclas"},
        KEYS_TITLE = {"Keys of a keyboard or gamepad", "Клавиши клавиатуры и геймпада", "Tasten von Tastatur und Gamepad", "Klawisze klawiatury i pada",
            "Touches du clavier et de la manette", "Tasti di tastiera e gamepad", "Teclas del teclado y del mando"},
        DONE = {"Done", "Готово", "Fertig", "Gotowe", "Terminé", "Fatto", "Hecho"},
        RESTART_NAME = {"Restart", "Перезапуск", "Neustart", "Restart", "Redémarrer", "Riavvia", "Reiniciar"},
        ONLINE_UNREACHABLE = {"The online server could not be reached. Check the connection and server name, then select ONLINE again.",
            "Не удалось связаться с сервером. Проверьте соединение и имя сервера, затем снова выберите ONLINE.",
            "Der Online-Server ist nicht erreichbar. Verbindung und Servernamen prüfen und ONLINE erneut wählen.",
            "Serwer online jest nieosiągalny. Sprawdź połączenie i nazwę serwera, potem wybierz ONLINE ponownie.",
            "Le serveur est injoignable. Vérifiez la connexion et le nom du serveur, puis choisissez à nouveau ONLINE.",
            "Il server non è raggiungibile. Controlla la connessione e il nome del server, poi seleziona di nuovo ONLINE.",
            "No se pudo contactar con el servidor. Comprueba la conexión y el nombre del servidor y elige ONLINE otra vez."},
        RESTART_TITLE = {"Restart the game to use the new settings", "Перезапустить игру, чтобы применить новое", "Spiel neu starten und Neues übernehmen",
            "Uruchom grę ponownie z nowymi ustawieniami", "Relancer le jeu avec les nouveaux réglages", "Riavvia il gioco con le nuove impostazioni",
            "Reiniciar el juego con los nuevos ajustes"};

    private final GameActivity activity;
    private final OptionActions actions;
    private final String language;
    private final int spoken;
    private final List<PortOptions.Row> rows = new ArrayList<>(); /* null: a row of the page itself */
    private final List<String> keys = new ArrayList<>();
    private final Map<String, String> atStart = new HashMap<>();
    private boolean calibrationShown;
    private long calibrated; /* the time of the last calibration while its row says "Done" */

    /** `language`: the one the game runs in; its fonts have no other letters. */
    GamePages(GameActivity activity, String language) {
        this.activity = activity; this.language = language; actions = new OptionActions(activity);
        int at = 0;
        for (int i = 0; i < LANGUAGES.length; ++i) if (LANGUAGES[i].equals(language)) at = i;
        spoken = at;
        for (String[] section : PortOptions.sections(activity, language))
            for (PortOptions.Row row : PortOptions.rows(activity, section[0], language)) if (!row.live && actions.raw(row) != null) atStart.put(row.key, actions.raw(row));
        push();
    }
    /** The game writes its menus in capitals. */
    private String big(String text) { return text.toUpperCase(new java.util.Locale(CODES[spoken])); }
    private String say(String[] texts) { return texts[spoken]; }
    /** The language the pages speak (the game's resolved language) and its code (GraphicsNotice). */
    String gameLanguage() { return language; }
    String code() { return CODES[spoken]; }
    private String section(String id) {
        for (String[] s : PortOptions.sections(activity, language)) if (s[0].equals(id)) return s[1];
        return id;
    }
    private void add(List<String> out, int page, int type, int position, int count, String key, String section, String name, String title, String hint, String value, PortOptions.Row row) {
        rows.add(row); keys.add(key);
        for (String s : new String[] {Integer.toString(page), Integer.toString(type), Integer.toString(position), Integer.toString(count), key, section}) out.add(s);
        for (String s : new String[] {name, title, hint, value}) out.add(big(s));
    }
    private void add(List<String> out, int page, PortOptions.Row row) {
        int type = "bool".equals(row.type) ? BOOL : ("action".equals(row.type) || "text".equals(row.type)) ? ACTION : VALUE;
        String hint = row.hint(actions.raw(row));
        if (!row.live && type != ACTION) hint = hint.isEmpty() ? say(LATER) : hint + " " + say(LATER);
        String value = type == ACTION ? say(!"tilt_calibrate".equals(row.key) ? OPEN_TEXT : calibrated != 0 && activity.drivingControls.tiltCalibrationSucceeded() ? DONE : APPLY) : type == BOOL ? "" : actions.shown(row);
        add(out, page, type, actions.position(row), actions.count(row), row.key, row.section, row.shortTitle, row.title, hint, value, row);
    }
    /** Everything the host draws. Called after each change; the host redraws the open page. */
    void push() {
        List<String> out = new ArrayList<>();
        rows.clear(); keys.clear();
        out.add(big(section("controls"))); out.add(big(say(TITLE))); out.add(big(section("cheats"))); out.add(big(say(ABOUT)));
        boolean restart = false;
        for (String[] section : PortOptions.sections(activity, language)) for (PortOptions.Row row : PortOptions.rows(activity, section[0], language)) {
            if (!actions.wanted(row)) continue;
            if (atStart.containsKey(row.key) && !atStart.get(row.key).equals(actions.raw(row))) restart = true;
            if ("control_layout".equals(row.key)) add(out, PORT, row);   /* the owner looks for it on both pages */
            add(out, "controls".equals(section[0]) ? CONTROLS : "cheats".equals(section[0]) ? EXTRAS : PORT, row);
        }
        add(out, CONTROLS, ACTION, 0, 0, "game_keys", "controls", say(KEYS_NAME), say(KEYS_TITLE), "", say(OPEN_TEXT), null);
        add(out, PORT, ACTION, 0, 0, "extras", "extras", say(EXTRAS_NAME), section("cheats"), "", say(OPEN_TEXT), null);
        if (restart) add(out, PORT, ACTION, 0, 0, "restart", "game", say(RESTART_NAME), say(RESTART_TITLE), "", say(APPLY), null);
        GameActivity.nativeUiPages(out.toArray(new String[0]));
    }
    void poll() {
        int onlineNotice = GameActivity.nativeOnlineNotice();
        if (onlineNotice != 0) {
            for (PortOptions.Row option : PortOptions.rows(activity, "online", language))
                if ("online".equals(option.key)) new android.app.AlertDialog.Builder(activity)
                    .setTitle(option.title).setMessage(onlineNotice == 2 ? say(ONLINE_UNREACHABLE) : option.hint).setPositiveButton(android.R.string.ok, null).show();
        }

        boolean changed = false;
        boolean success = activity.drivingControls.tiltCalibrationSucceeded();
        if (success != calibrationShown) { calibrationShown = success; if (success) calibrated = android.os.SystemClock.uptimeMillis(); changed = true; }
        if (calibrated != 0 && android.os.SystemClock.uptimeMillis() - calibrated > 2000) { calibrated = 0; changed = true; }
        for (int event; (event = GameActivity.nativeUiPageEvent()) != 0; ) {
            int op = event >>> 28, at = event >> 16 & 0xFFF, value = event & 0xFFFF;
            if (op == SHOW) { changed = true; continue; }
            if (at >= rows.size()) continue;
            PortOptions.Row row = rows.get(at);
            if (row == null) { if (op == OPEN && "restart".equals(keys.get(at))) activity.restartGame(); continue; }
            if (op == OPEN) { actions.activate(row); if ("tilt_calibrate".equals(row.key)) calibrated = android.os.SystemClock.uptimeMillis(); }
            else if (op == SET) actions.moveTo(row, value);
            else if ("range".equals(row.type)) actions.moveTo(row, actions.position(row) + (value != 0 ? 1 : -1));
            else actions.change(row, value != 0 ? 1 : -1);
            android.util.Log.i("SplitSecond", "[pages] " + row.key + " = " + (row.key.startsWith("online") ? "<private>" : actions.raw(row)));
            changed = true;
        }
        if (changed) push();
    }
}
