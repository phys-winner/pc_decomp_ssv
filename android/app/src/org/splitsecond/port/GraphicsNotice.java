package org.splitsecond.port;

import java.util.LinkedHashMap;
import java.util.Map;

/** The notice for graphics quality 3 ("Very high"): the level only doubles the width and the height
 *  of the picture (the device draws four times as many pixels), it adds no effects over level 2
 *  ("High"). Both the launcher (LauncherHooks, through PortHooks.Offer) and the game (GameActivity,
 *  over the port's pages) build their question on these pure functions; the texts are in the port's
 *  seven languages, addressed by code ("en", "ru", …). */
public final class GraphicsNotice {
    /** The choices key that records the question as shown, in the launcher's choices file. */
    public static final String SEEN = "notice.graphics_very_high";
    /** Order: the port's languages (port.json "languages"). */
    private static final String[] LANGUAGES = {"en", "ru", "de", "pl", "fr", "it", "es"};
    private static final String[]
        TITLE = {"Very high quality", "Очень высокое качество", "Sehr hohe Qualität", "Bardzo wysoka jakość",
            "Qualité très haute", "Qualità molto alta", "Calidad muy alta"},
        ONLY_DOUBLES = {
            "This level only doubles the render scale in width and height. It adds no effects over High, and the device draws four times as many pixels.",
            "Этот уровень лишь вдвое увеличивает масштаб рендера по ширине и высоте. Новых эффектов по сравнению с «Высоким» он не добавляет, а устройство рисует вчетверо больше точек.",
            "Diese Stufe verdoppelt nur Breite und Höhe des Bildes. Gegenüber Hoch bringt sie keine neuen Effekte, und das Gerät zeichnet viermal so viele Pixel.",
            "Ten poziom tylko podwaja szerokość i wysokość obrazu. W porównaniu z wysoką nie dodaje nowych efektów, a urządzenie rysuje cztery razy więcej pikseli.",
            "Ce niveau ne fait que doubler la largeur et la hauteur de l’image. Il n’ajoute aucun effet par rapport à Haute, et l’appareil dessine quatre fois plus de pixels.",
            "Questo livello raddoppia solo larghezza e altezza dell’immagine. Non aggiunge effetti rispetto ad Alta, e il dispositivo disegna quattro volte più pixel.",
            "Este nivel solo duplica el ancho y el alto de la imagen. No añade efectos respecto a Alta, y el dispositivo dibuja cuatro veces más píxeles."},
        WITH_SCALE = {
            "Switch to High and 100 % 3D resolution? The game will use less energy.",
            "Поставить «Высокое» качество и разрешение 3D 100 %? Игра будет расходовать меньше энергии.",
            "Auf Hoch und 3D-Auflösung 100 % wechseln? Das Spiel verbraucht dann weniger Energie.",
            "Przełączyć na wysoką i rozdzielczość 3D 100 %? Gra będzie zużywać mniej energii.",
            "Passer en Haute et en Résolution 3D 100 % ? Le jeu consommera moins d’énergie.",
            "Passare ad Alta e Risoluzione 3D al 100 %? Il gioco consumerà meno energia.",
            "¿Cambiar a Alta y Resolución 3D al 100 %? El juego consumirá menos energía."},
        WITHOUT_SCALE = {
            "Switch to High? The game will use less energy.",
            "Поставить «Высокое» качество? Игра будет расходовать меньше энергии.",
            "Auf Hoch wechseln? Das Spiel verbraucht dann weniger Energie.",
            "Przełączyć na wysoką? Gra będzie zużywać mniej energii.",
            "Passer en Haute ? Le jeu consommera moins d’énergie.",
            "Passare ad Alta? Il gioco consumerà meno energia.",
            "¿Cambiar a Alta? El juego consumirá menos energía."},
        ACCEPT = {"Switch", "Поставить", "Wechseln", "Przełącz", "Changer", "Cambia", "Cambiar"},
        DECLINE = {"Keep", "Оставить", "Behalten", "Zostaw", "Garder", "Mantieni", "Dejar"};

    private GraphicsNotice() { }

    /** The question is due: the stored quality is 3 and the player has not seen it yet (a null or
     *  empty record counts as not seen). */
    public static boolean due(String quality, String seen) {
        return "3".equals(quality) && !"1".equals(seen);
    }

    /** What the accept button saves: quality 2 ("High") always, the render scale 100 only when it is
     *  not 100 already ("auto" counts as not 100); null when the question is not about quality 3. */
    public static Map<String, String> offer(String quality, String scale) {
        if (!"3".equals(quality)) return null;
        Map<String, String> values = new LinkedHashMap<>();
        values.put("graphics_quality", "2");
        if (!"100".equals(scale)) values.put("render_scale", "100");
        return values;
    }

    public static String title(String language) { return pick(language, TITLE); }

    public static String accept(String language) { return pick(language, ACCEPT); }

    public static String decline(String language) { return pick(language, DECLINE); }

    /** What the level does, then the question: with the render scale, or about the quality alone. */
    public static String message(String language, boolean scaleToo) {
        return pick(language, ONLY_DOUBLES) + "\n\n" + pick(language, scaleToo ? WITH_SCALE : WITHOUT_SCALE);
    }

    /** The language's text, English when the code is unknown (the port's languages have every text). */
    private static String pick(String language, String[] texts) {
        for (int i = 0; i < LANGUAGES.length; ++i) if (LANGUAGES[i].equals(language) && !texts[i].isEmpty()) return texts[i];
        return texts[0];
    }
}
