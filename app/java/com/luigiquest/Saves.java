package com.luigiquest;

import android.app.Activity;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.os.Environment;
import android.provider.MediaStore;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * Copies of the player's saves as a zip in the headset's Download folder: removing the app deletes its own folder,
 * but not that one. No permission is needed for the app's own files there; one from an earlier installation the player chooses.
 */
final class Saves {
    static final int REQUEST = 7301;
    private static final int KEPT = 5;
    private static final long MOST = 200L << 20;  // a backup is a few MB
    private static final String DATA = "Luigi's Mansion Recompiled", FOLDER = Environment.DIRECTORY_DOWNLOADS + "/LMQuest/", NAME = "LMQuest-saves";
    private static final String[] REGIONS = {"USA", "PAL", "JPN"};

    private static native void nativeSaid(String text);

    private static void say(String text) {
        try {
            nativeSaid(text);
        } catch (UnsatisfiedLinkError e) {
            android.util.Log.i("LMQuest", text);
        }
    }

    /** The memory cards ("USA/Card A" and so on). */
    private static List<File> files(File ext) {
        List<File> all = new ArrayList<>();
        for (String region : REGIONS) {
            File[] cards = new File(new File(ext, DATA), region).listFiles((d, n) -> n.startsWith("Card "));
            if (cards != null) for (File c : cards) add(all, c, 0);
        }
        return all;
    }

    private static void add(List<File> all, File f, int deep) {
        if (f.isFile()) all.add(f);
        File[] in = f.isDirectory() && deep < 4 ? f.listFiles() : null;
        if (in != null) for (File g : in) add(all, g, deep + 1);
    }

    static void daily(Activity a) {
        Thread t = new Thread(() -> backup(a, false), "Saves");
        t.setPriority(Thread.MIN_PRIORITY);
        t.start();
    }

    static synchronized void backup(Context a, boolean asked) {
        try {
            File ext = a.getExternalFilesDir(null);
            List<File> all = files(ext);
            if (all.isEmpty()) {
                if (asked) say("There are no saves yet");
                return;
            }
            long mark = all.size();
            for (File f : all) mark = mark * 31 + f.lastModified() * 7 + f.length();
            SharedPreferences seen = a.getSharedPreferences("saves", Context.MODE_PRIVATE);
            String day = new SimpleDateFormat("yyyy-MM-dd", Locale.US).format(new Date());
            if (!asked && (seen.getLong("mark", 0) == mark || day.equals(seen.getString("day", "")))) return;

            ContentResolver r = a.getContentResolver();
            ContentValues v = new ContentValues();
            String name = NAME + "-" + (asked ? new SimpleDateFormat("yyyy-MM-dd-HHmmss", Locale.US).format(new Date()) : day) + ".zip";
            v.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
            v.put(MediaStore.MediaColumns.MIME_TYPE, "application/zip");
            v.put(MediaStore.MediaColumns.RELATIVE_PATH, FOLDER);
            v.put(MediaStore.MediaColumns.IS_PENDING, 1);
            Uri to = r.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
            if (to == null) throw new IOException("the Download folder cannot be used");
            try {
                OutputStream raw = r.openOutputStream(to);
                if (raw == null) throw new IOException("the Download folder cannot be written");
                try (ZipOutputStream zip = new ZipOutputStream(raw)) {
                    int cut = ext.getPath().length() + 1;
                    for (File f : all) {
                        zip.putNextEntry(new ZipEntry(f.getPath().substring(cut)));
                        try (InputStream in = new FileInputStream(f)) {
                            copy(in, zip, MOST);
                        }
                        zip.closeEntry();
                    }
                }
            } catch (IOException | RuntimeException e) {
                r.delete(to, null, null);
                throw e;
            }
            v.clear();
            v.put(MediaStore.MediaColumns.IS_PENDING, 0);
            r.update(to, v, null, null);
            seen.edit().putLong("mark", mark).putString("day", day).apply();
            clear(r);
            say("Backed up: Download/LMQuest/" + name);
        } catch (Exception e) {
            say("The backup did not work: " + e.getMessage());
        }
    }

    /** Only the newest few of this installation's own stay. */
    private static void clear(ContentResolver r) {
        String[] want = {MediaStore.MediaColumns._ID};
        String[] is = {FOLDER, NAME + "-%"};
        try (Cursor c = r.query(MediaStore.Downloads.EXTERNAL_CONTENT_URI, want, MediaStore.MediaColumns.RELATIVE_PATH + "=? AND " + MediaStore.MediaColumns.DISPLAY_NAME + " LIKE ?",
                is, MediaStore.MediaColumns._ID + " DESC")) {
            for (int i = 0; c != null && c.moveToNext(); i++)
                if (i >= KEPT) r.delete(ContentUris.withAppendedId(MediaStore.Downloads.EXTERNAL_CONTENT_URI, c.getLong(0)), null, null);
        } catch (RuntimeException e) {
            android.util.Log.w("LMQuest", "old backups", e);
        }
    }

    static void ask(Activity a) {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
        try {
            a.startActivityForResult(i, REQUEST);
        } catch (RuntimeException e) {
            say("This headset has no file window. Use the way below");
        }
    }

    static void chosen(Context a, Uri uri) {
        if (uri == null) {
            say("No file was chosen");
            return;
        }
        try (InputStream in = a.getContentResolver().openInputStream(uri)) {
            if (in == null) throw new IOException("the file cannot be opened");
            restore(a, in);
        } catch (Exception e) {
            say("Nothing was changed: " + e.getMessage());
        }
    }

    static void restoreFile(Context a, File f) {
        try {
            try (InputStream in = new FileInputStream(f)) {
                restore(a, in);
            }
            Files.deleteIfExists(f.toPath());
        } catch (Exception e) {
            say("Nothing was changed: " + e.getMessage());
        }
    }

    private static boolean wanted(String name) {
        if (name.contains("..") || name.contains("\\")) return false;
        for (String region : REGIONS)
            if (name.startsWith(DATA + "/" + region + "/Card ")) return true;
        return false;
    }

    /** All of it is unpacked and checked first; then each file takes its place, and what was there is kept as "before restore". */
    private static synchronized void restore(Context a, InputStream from) throws IOException {
        File ext = a.getExternalFilesDir(null), tmp = new File(ext, ".restoring");
        remove(tmp);
        List<String> names = new ArrayList<>();
        long left = MOST;
        try (ZipInputStream zip = new ZipInputStream(from)) {
            for (ZipEntry e; (e = zip.getNextEntry()) != null; ) {
                String name = e.getName();
                if (e.isDirectory() || !wanted(name) || names.size() >= 500) continue;
                File to = new File(tmp, name);
                Files.createDirectories(to.getParentFile().toPath());
                try (OutputStream out = Files.newOutputStream(to.toPath())) {
                    left -= copy(zip, out, left);
                }
                names.add(name);
            }
        }
        if (names.isEmpty()) {
            remove(tmp);
            throw new IOException("this is not a backup of LMQuest's saves");
        }
        File old = new File(ext, "saves before restore");
        remove(old);
        int cut = ext.getPath().length() + 1;
        for (File f : files(ext)) {
            File to = new File(old, f.getPath().substring(cut));
            Files.createDirectories(to.getParentFile().toPath());
            Files.move(f.toPath(), to.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
        for (String n : names) {
            File to = new File(ext, n);
            Files.createDirectories(to.getParentFile().toPath());
            Files.move(new File(tmp, n).toPath(), to.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
        remove(tmp);
        say("Your saves are back");
    }

    private static long copy(InputStream in, OutputStream out, long most) throws IOException {
        byte[] b = new byte[65536];
        long n = 0;
        for (int k; (k = in.read(b)) > 0; ) {
            n += k;
            if (n > most) throw new IOException("the file is too large");
            out.write(b, 0, k);
        }
        return n;
    }

    private static void remove(File f) {
        File[] in = f.isDirectory() ? f.listFiles() : null;
        if (in != null) for (File g : in) remove(g);
        f.delete();
    }
}
