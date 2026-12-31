"""The graphics quality 3 notice (GraphicsNotice): due, offer and the texts of 7 languages, on the PC."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
java = Path(os.environ.get('JAVA_HOME', 'C:/Portable/jdk-24.0.1')) / 'bin'
CHECK = r'''
import org.splitsecond.port.GraphicsNotice;
import java.util.Map;

public class GraphicsNoticeCheck {
    public static void main(String[] args) {
        assert GraphicsNotice.due("3", null) : "quality 3, never seen";
        assert GraphicsNotice.due("3", "") : "an empty record counts as not seen";
        assert !GraphicsNotice.due("3", "1") : "already seen";
        assert !GraphicsNotice.due("2", null) && !GraphicsNotice.due("2", "1") : "not level 3";
        Map<String, String> both = GraphicsNotice.offer("3", "auto");
        assert both.size() == 2 && "2".equals(both.get("graphics_quality")) && "100".equals(both.get("render_scale")) : both;
        Map<String, String> high = GraphicsNotice.offer("3", "100");
        assert high.size() == 1 && "2".equals(high.get("graphics_quality")) && !high.containsKey("render_scale") : high;
        Map<String, String> eighty = GraphicsNotice.offer("3", "80");
        assert eighty.size() == 2 && "100".equals(eighty.get("render_scale")) : eighty;
        assert GraphicsNotice.offer("2", "auto") == null && GraphicsNotice.offer(null, "auto") == null : "only level 3";
        String[] languages = {"en", "ru", "de", "pl", "fr", "it", "es"};
        for (String language : languages) {
            for (boolean scale : new boolean[] {true, false}) {
                String message = GraphicsNotice.message(language, scale);
                assert message != null && message.length() > 60 && message.indexOf("\n\n") > 0 : language;
                if (!language.equals("en")) assert !message.equals(GraphicsNotice.message("en", scale)) : language;
                if (!scale) assert !message.contains("100") : message;
            }
            assert !GraphicsNotice.title(language).isEmpty() && !GraphicsNotice.accept(language).isEmpty()
                && !GraphicsNotice.decline(language).isEmpty() : language;
            if (!language.equals("en")) {
                assert !GraphicsNotice.title(language).equals(GraphicsNotice.title("en")) : language;
                assert !GraphicsNotice.accept(language).equals(GraphicsNotice.accept("en")) : language;
                assert !GraphicsNotice.decline(language).equals(GraphicsNotice.decline("en")) : language;
            }
        }
        System.out.println("PASS GraphicsNotice: due, offer for every scale and the texts of 7 languages");
    }
}
'''

with tempfile.TemporaryDirectory(prefix="graphics-notice-") as temp:
    check = Path(temp) / "GraphicsNoticeCheck.java"
    check.write_text(CHECK, encoding="utf-8")
    subprocess.run([str(java / 'javac.exe'), '-encoding', 'UTF-8', '-d', temp,
                    str(root / 'android/app/src/org/splitsecond/port/GraphicsNotice.java'), str(check)], check=True)
    subprocess.run([str(java / 'java.exe'), '-ea', '-cp', temp, 'GraphicsNoticeCheck'], check=True)
