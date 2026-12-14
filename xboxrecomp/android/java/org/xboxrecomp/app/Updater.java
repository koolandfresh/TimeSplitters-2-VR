package org.xboxrecomp.app;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInstaller;
import android.os.Build;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;
import org.libsdl.app.SDLActivity;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.UnknownHostException;

/*
 * The VR menu's UPDATE TO LATEST row (src/vr/vr_core.c, through vr_rt_update
 * in src/vr/vr_openxr.c): the latest release of the project the title names
 * in the menu's foot (xbox_vr_menu_link "github.com/<owner>/<repo>").
 *
 * A press asks GitHub for the latest release. When its version is newer
 * than this build's, the notes of every release since this build's are
 * kept (notes()), for the VR menu's WHAT'S NEW window to show; nothing is
 * downloaded until its INSTALL is pressed (pressInstall), which downloads
 * the release's APK into the app's files folder (updates/) and hands it to
 * the system's installer, which asks to confirm. The release is signed with
 * the same key, so it installs over this one and the app's data (saves,
 * settings) stays. If the install does not go through, the APK stays in
 * updates/ to install another way. A release may carry other downloads
 * (the PC version's .zip): only its .apk is taken.
 *
 * Everything runs on a thread of its own; status() is what the row shows.
 */
public final class Updater {
    private static final String TAG = "xboxrecomp";
    private static final String ACTION = "org.xboxrecomp.app.UPDATE_STATUS";

    private static volatile String said = "";
    private static volatile boolean busy;
    private static volatile String version, url, file;   // the newer release found
    private static volatile String notes = "";            // what changed since this build (notes())
    private static volatile long size;
    private static BroadcastReceiver receiver;

    private Updater() {}

    /* What the row shows now: up to 20 characters, "" when idle. */
    public static String status() {
        return said;
    }

    /* Check for a newer release (the row, or the foot's notice): its notes
     * are kept for the window, nothing is downloaded. */
    public static void press(final String repo) {
        run(repo, false);
    }

    /* The window's INSTALL: download and install the release the last check
     * found (checking first if none was). */
    public static void pressInstall(final String repo) {
        run(repo, true);
    }

    /* What changed since this build, release by release, newest first, as
     * plain text: a line starting with '#' is a release's heading, "- " a
     * point. "" until a check finds a newer release. */
    public static String notes() {
        return notes;
    }

    /* The newer release's version ("1.2.0"), or "". */
    public static String latest() {
        String v = version;
        return url != null && v != null ? v : "";
    }

    private static void run(final String repo, final boolean go) {
        if (busy)
            return;
        busy = true;
        final boolean install = go && url != null;
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    if (install)
                        install();
                    else {
                        check(repo);
                        if (go && url != null)
                            install();
                    }
                } catch (Exception e) {
                    Log.e(TAG, "update: " + e);
                    url = null;
                    String m = e instanceof UnknownHostException ? "no internet"
                             : e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName();
                    said = cut("Failed: " + m);
                } finally {
                    busy = false;
                }
            }
        }, "update").start();
    }

    private static String cut(String s) {
        return s.length() > 20 ? s.substring(0, 20) : s;
    }

    private static HttpURLConnection open(String where) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(where).openConnection();
        c.setConnectTimeout(15000);
        c.setReadTimeout(30000);
        c.setRequestProperty("User-Agent", "xboxrecomp-updater");
        c.setInstanceFollowRedirects(true);
        int code = c.getResponseCode();
        if (code != 200) {
            c.disconnect();
            throw new IOException(code == 404 ? "no release" : "HTTP " + code);
        }
        return c;
    }

    /* 1.10.0 > 1.9.2; parts past the digits ("-dev") count as nothing. */
    private static int compare(String a, String b) {
        String[] x = a.split("\\."), y = b.split("\\.");
        for (int i = 0; i < Math.max(x.length, y.length); i++) {
            int p = i < x.length ? lead(x[i]) : 0, q = i < y.length ? lead(y[i]) : 0;
            if (p != q)
                return p < q ? -1 : 1;
        }
        return 0;
    }

    private static int lead(String s) {
        int n = 0;
        for (int i = 0; i < s.length() && Character.isDigit(s.charAt(i)) && i < 8; i++)
            n = n * 10 + (s.charAt(i) - '0');
        return n;
    }

    private static void check(String repo) throws Exception {
        said = "Checking...";
        Context ctx = SDLActivity.getContext();
        HttpURLConnection c = open("https://api.github.com/repos/" + repo + "/releases/latest");
        ByteArrayOutputStream body = new ByteArrayOutputStream();
        try (InputStream in = c.getInputStream()) {
            byte[] b = new byte[16384];
            int k;
            while ((k = in.read(b)) > 0)
                body.write(b, 0, k);
        } finally {
            c.disconnect();
        }
        JSONObject r = new JSONObject(body.toString("UTF-8"));
        String tag = r.getString("tag_name");
        String v = tag.startsWith("v") || tag.startsWith("V") ? tag.substring(1) : tag;
        JSONArray assets = r.getJSONArray("assets");
        for (int i = 0; i < assets.length(); i++) {
            JSONObject a = assets.getJSONObject(i);
            String name = a.getString("name");
            if (name.endsWith(".apk") && name.indexOf('/') < 0) {
                String mine = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0).versionName;
                Log.i(TAG, "update: latest release " + tag + " (" + name + "), this build " + mine);
                if (mine != null && compare(v, mine) <= 0) {
                    said = cut("Up to date: " + mine);
                    return;
                }
                version = v;
                file = name;
                size = a.optLong("size");
                String n;
                try {
                    n = news(repo, mine);
                } catch (Exception e) {
                    Log.e(TAG, "update: no release notes: " + e);
                    n = "";
                }
                if (n.isEmpty())
                    n = "#Version " + v + "\n" + plain(r.optString("body", ""));
                notes = n;
                url = a.getString("browser_download_url");
                said = cut("v" + v + " available");
                return;
            }
        }
        said = cut("No APK in " + tag);
    }

    /* The notes of every published release newer than `mine`, newest first:
     * each release's "New in" part (its body up to "### Install"), as plain
     * text. At most the last 30 releases. */
    private static String news(String repo, String mine) throws Exception {
        HttpURLConnection c = open("https://api.github.com/repos/" + repo + "/releases?per_page=30");
        ByteArrayOutputStream body = new ByteArrayOutputStream();
        try (InputStream in = c.getInputStream()) {
            byte[] b = new byte[16384];
            int k;
            while ((k = in.read(b)) > 0 && body.size() < (4 << 20))
                body.write(b, 0, k);
        } finally {
            c.disconnect();
        }
        JSONArray all = new JSONArray(body.toString("UTF-8"));
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < all.length(); i++) {
            JSONObject r = all.getJSONObject(i);
            if (r.optBoolean("draft") || r.optBoolean("prerelease"))
                continue;
            String tag = r.optString("tag_name", "");
            String v = tag.startsWith("v") || tag.startsWith("V") ? tag.substring(1) : tag;
            if (v.isEmpty() || (mine != null && compare(v, mine) <= 0))
                continue;
            if (out.length() > 0)
                out.append('\n');
            out.append("#Version ").append(v).append('\n').append(plain(r.optString("body", "")));
        }
        return out.toString();
    }

    /* A release's body as the window shows it: from its "New in" line (the
     * whole body where there is none) to "### Install", without the
     * markdown: bold and code marks gone, links as their text, "* " points
     * as "- ", headings as plain lines. Blank lines kept, one at a time. */
    static String plain(String md) {
        String[] lines = md.replace("\r", "").split("\n");
        int from = 0;
        for (int i = 0; i < lines.length; i++)
            if (lines[i].trim().toLowerCase().startsWith("new in")) {
                from = i + 1;
                break;
            }
        StringBuilder out = new StringBuilder();
        boolean blank = true;
        for (int i = from; i < lines.length; i++) {
            String l = lines[i].trim();
            if (l.toLowerCase().startsWith("### install"))
                break;
            if (l.isEmpty()) {
                if (!blank)
                    out.append('\n');
                blank = true;
                continue;
            }
            l = l.replaceAll("\\[([^\\]]*)\\]\\([^)]*\\)", "$1")
                 .replace("**", "").replace("`", "").replaceAll("^#+\\s*", "");
            if (l.startsWith("* ") || l.startsWith("+ "))
                l = "- " + l.substring(2);
            out.append(l).append('\n');
            blank = false;
        }
        return out.toString().trim();
    }

    private static void install() throws Exception {
        Context ctx = SDLActivity.getContext();
        File dir = new File(ctx.getExternalFilesDir(null), "updates");
        if (!dir.isDirectory() && !dir.mkdirs())
            throw new IOException("no folder");
        File apk = new File(dir, file), part = new File(dir, file + ".part");

        said = "Downloading...";
        HttpURLConnection c = open(url);
        long total = c.getContentLengthLong() > 0 ? c.getContentLengthLong() : size, got = 0;
        try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(part)) {
            byte[] b = new byte[1 << 16];
            int k;
            while ((k = in.read(b)) > 0) {
                out.write(b, 0, k);
                got += k;
                if (total > 0)
                    said = "Downloading " + Math.min(99, got * 100 / total) + "%";
            }
        } finally {
            c.disconnect();
        }
        if (total > 0 && got != total)
            throw new IOException("download cut");
        apk.delete();
        if (!part.renameTo(apk))
            throw new IOException("cannot save");
        Log.i(TAG, "update: " + apk + " downloaded, " + got + " bytes");

        said = "Installing...";
        PackageInstaller pi = ctx.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams p =
            new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        p.setAppPackageName(ctx.getPackageName());
        int id = pi.createSession(p);
        try (PackageInstaller.Session s = pi.openSession(id)) {
            try (InputStream in = new FileInputStream(apk);
                 OutputStream out = s.openWrite("base.apk", 0, apk.length())) {
                byte[] b = new byte[1 << 16];
                int k;
                while ((k = in.read(b)) > 0)
                    out.write(b, 0, k);
                s.fsync(out);
            }
            listen(ctx);
            Intent i = new Intent(ACTION).setPackage(ctx.getPackageName());
            int flags = PendingIntent.FLAG_UPDATE_CURRENT |
                        (Build.VERSION.SDK_INT >= 31 ? 0x02000000 /* FLAG_MUTABLE: the installer adds its result */ : 0);
            s.commit(PendingIntent.getBroadcast(ctx, id, i, flags).getIntentSender());
        }
        url = null;
        notes = "";
    }

    /* The installer's answers: its confirmation to show, then the result. */
    private static synchronized void listen(Context ctx) {
        if (receiver != null)
            return;
        receiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context c, Intent i) {
                int st = i.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
                if (st == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                    Intent confirm = i.getParcelableExtra(Intent.EXTRA_INTENT);
                    if (confirm != null) {
                        confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        try {
                            c.startActivity(confirm);
                            said = "Confirm the install";
                        } catch (Exception e) {
                            Log.e(TAG, "update: cannot show the installer: " + e);
                            said = "Saved in updates/";
                        }
                    }
                } else if (st == PackageInstaller.STATUS_SUCCESS) {
                    said = "Installed";
                } else {
                    Log.e(TAG, "update: install failed, " + st + ": " +
                          i.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
                    said = st == PackageInstaller.STATUS_FAILURE_ABORTED ? "Install cancelled"
                                                                         : cut("Install failed (" + st + ")");
                }
            }
        };
        IntentFilter f = new IntentFilter(ACTION);
        if (Build.VERSION.SDK_INT >= 33)
            ctx.registerReceiver(receiver, f, 4 /* RECEIVER_NOT_EXPORTED */);
        else
            ctx.registerReceiver(receiver, f);
    }
}
