package org.xboxrecomp.app;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/*
 * Whether a newer release is out, asked once as the app starts.
 *
 * The address is the manifest's xboxrecomp.update_check (make_apk.py
 * --update-check): one that answers as GitHub's releases/latest does, a JSON
 * object whose tag_name is the release's version ("v1.1.6" or "1.1.6").
 * Empty, nothing is asked. The answer is compared with the app's own
 * versionName, number by number; when the release is newer its version is
 * written to update.txt in the files folder (the game's working folder),
 * which the VR menu reads for its foot (vr_core.c, menu_update). Otherwise
 * the file is removed, so an update installed clears the notice.
 *
 * It runs on a thread of its own and never holds up the start: no network,
 * a slow answer (5 seconds) or a refusal (a private repository answers 404)
 * leaves the last answer where it is. The request carries no more than any
 * client's: a generic User-Agent and the Accept header.
 */
final class UpdateCheck {
    static final String FILE = "update.txt";

    private UpdateCheck() {}

    static void start(Context ctx) {
        final Context app = ctx.getApplicationContext();
        final String url = meta(app, "xboxrecomp.update_check");
        if (url == null || url.isEmpty())
            return;
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                check(app, url);
            }
        }, "update-check");
        t.setDaemon(true);
        t.start();
    }

    private static void check(Context app, String url) {
        String mine = version(app);
        File dir = app.getExternalFilesDir(null);
        if (mine == null || dir == null)
            return;
        HttpURLConnection c = null;
        try {
            c = (HttpURLConnection) new URL(url).openConnection();
            c.setConnectTimeout(5000);
            c.setReadTimeout(5000);
            c.setRequestProperty("Accept", "application/vnd.github+json");
            c.setRequestProperty("User-Agent", "xboxrecomp-update-check");
            if (c.getResponseCode() != 200)
                return;
            InputStream in = c.getInputStream();
            ByteArrayOutputStream body = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0 && body.size() < (1 << 20))
                body.write(buf, 0, n);
            in.close();
            String tag = new JSONObject(body.toString("UTF-8")).optString("tag_name", "");
            String latest = tag.startsWith("v") || tag.startsWith("V") ? tag.substring(1) : tag;
            File f = new File(dir, FILE);
            if (!latest.isEmpty() && newer(latest, mine)) {
                FileOutputStream out = new FileOutputStream(f);
                out.write(latest.getBytes("UTF-8"));
                out.close();
            } else if (!latest.isEmpty()) {
                f.delete();
            }
        } catch (Exception e) {
            // no answer: the last one stands
        } finally {
            if (c != null)
                c.disconnect();
        }
    }

    /* a newer than b, comparing the dotted numbers in turn ("1.1.10" > "1.1.9"). */
    static boolean newer(String a, String b) {
        String[] x = a.split("[.]"), y = b.split("[.]");
        for (int i = 0; i < Math.max(x.length, y.length); i++) {
            int p = i < x.length ? number(x[i]) : 0, q = i < y.length ? number(y[i]) : 0;
            if (p != q)
                return p > q;
        }
        return false;
    }

    private static int number(String s) {
        int v = 0, i = 0;
        while (i < s.length() && Character.isDigit(s.charAt(i)) && v < 100000)
            v = v * 10 + (s.charAt(i++) - '0');
        return v;
    }

    private static String version(Context app) {
        try {
            return app.getPackageManager().getPackageInfo(app.getPackageName(), 0).versionName;
        } catch (PackageManager.NameNotFoundException e) {
            return null;
        }
    }

    private static String meta(Context app, String key) {
        try {
            ApplicationInfo ai = app.getPackageManager().getApplicationInfo(
                app.getPackageName(), PackageManager.GET_META_DATA);
            if (ai.metaData != null)
                return ai.metaData.getString(key);
        } catch (PackageManager.NameNotFoundException e) {
            // fall through
        }
        return null;
    }
}
