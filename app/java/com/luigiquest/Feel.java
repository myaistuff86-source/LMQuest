package com.luigiquest;

import android.app.Activity;
import java.lang.reflect.Method;
import java.util.Arrays;
import java.util.List;

/**
 * What happens to Luigi, felt on bHaptics gear: through bHaptics' own library, which hands it to the bHaptics Player app on
 * the headset. Without the library in the app, or without that app, nothing here runs.
 */
final class Feel implements Runnable {
    // quest_xr.cpp. Bits: 1 and 2 a hit (nativeHit says which), 4 air through the vacuum, 8 a ghost is held, 16 the game's rumble,
    // 32 the Game Boy rings, 64 left-handed; from bit 8 on the strength in percent. 0: off.
    private static native int nativeFeel();
    // The last hit: from bit 24 its number, bit 16 its kind, bit 12 the row of the vest, then the angle + 360 (0: from nowhere).
    private static native long nativeHit();
    private static native void nativeSay(String text);
    // For the haptics page: how the Player app is; a line for each piece of gear: place, battery, 1 connected, name (tabs between).
    private static native void nativeGear(String state, String gear);
    // A test the player asked for: its number, and in the last 8 bits which place (255: all).
    private static native long nativeTry();

    private static final String APP = "com.luigiquest";
    // The gear's numbers in bHaptics' library, and its motors. The vest: rows of 4 from the top, 16 in front, then 16 behind.
    private static final int VEST = 0, ARM_L = 1, ARM_R = 2, HEAD = 3, HAND_L = 4, HAND_R = 5, FOOT_L = 6, FOOT_R = 7, GLOVE_L = 8, GLOVE_R = 9;
    private static final int[] MOTORS = {32, 3, 3, 4, 3, 3, 3, 3, 8, 8};
    private static final int[] LEFT = {ARM_L, HAND_L, GLOVE_L}, RIGHT = {ARM_R, HAND_R, GLOVE_R};
    private static final int STEP = 50, LASTS = 85;
    private static final int ALL = 0, PUNCH = 1, BIG = 2, BITE = 3, FIRE = 4, ICE = 5, WATER = 6, SHOCK = 7, GRAB = 8;
    private static final int[] LONG = {450, 420, 750, 330, 1100, 1100, 600, 650, 650};  // how long each is felt, ms
    // Where the vest's columns are, in degrees: 0 the middle of the chest, 90 the right side. Column 0 is on the left, front and back.
    private static final int[] FRONT = {-55, -20, 20, 55}, BACK = {-125, -160, 160, 125};

    private final Object player;
    private final Method play, stopAll, devices, there;
    private final int[][] now = new int[MOTORS.length][];

    private Feel(Activity activity) throws Exception {
        Class<?> c = Class.forName("com.bhaptics.bhapticsmanger.SdkRequestHandler");
        player = c.getConstructor(Activity.class).newInstance(activity);
        c.getMethod("initialize", String.class, String.class, String.class).invoke(player, APP, "", "");
        play = c.getMethod("playMotors", String.class, int.class, int.class, int[].class);
        stopAll = c.getMethod("stopAll", String.class);
        devices = c.getMethod("getDeviceList");
        for (int i = 0; i < now.length; i++) now[i] = new int[MOTORS[i]];
        there = c.getMethod("isBhapticsUser");
    }

    static void start(Activity activity) {
        Feel feel = null;
        String how = "bHaptics: ready", state = "Not in this build";
        try {
            feel = new Feel(activity);
        } catch (ClassNotFoundException e) {
            how = "bHaptics: not built into this app";
        } catch (Throwable e) {
            how = "bHaptics: off (" + (e.getCause() != null ? e.getCause() : e) + ")";
            state = "Could not start";
        }
        final Feel all = feel;
        final String text = how, page = state;
        Thread t = new Thread(() -> {
            android.os.SystemClock.sleep(3000);  // the log is open by then
            say(text);
            if (all != null) all.run();
            else tell(page, "");
        }, "Feel");
        t.setDaemon(true);
        t.start();
    }

    private static void say(String text) {
        try {
            nativeSay(text);
        } catch (UnsatisfiedLinkError e) {
            android.util.Log.i("LMQuest", text);
        }
    }

    private static void tell(String state, String gear) {
        try {
            nativeGear(state, gear);
        } catch (UnsatisfiedLinkError e) {
            android.util.Log.w("LMQuest", "no headset part");
        }
    }

    /** The test, `t` ms after it began: the vest row by row, in front and then behind; everything else in three beats. */
    private void test(int place, int t) {
        for (int g = 0; g < now.length; g++) {
            final boolean vest = g == VEST && (place == 255 || place == VEST || place == 201 || place == 202);
            if (vest) {
                final int r = place == 202 ? 4 + t / 250 : t / 250;  // 8 rows of 250 ms
                if (r < (place == 201 ? 4 : 8)) row(4 * r, 80);
            } else if ((place == 255 || place == g || place == 200 && g == HEAD) && g != VEST && t < 1500 && t % 500 < 250) {
                all(g, 70);
            }
        }
    }

    private void all(int gear, int much) {
        for (int i = 0; i < now[gear].length; i++) now[gear][i] = Math.max(now[gear][i], much);
    }

    /** The hit, `t` ms after it began, on the vest; on what is worn elsewhere more simply. */
    private void hit(int kind, int angle, int row, boolean from, int t, int step) {
        final float left = 1 - (float) t / LONG[kind];  // of its time
        for (int m = 0; m < 32; m++) {
            final int r = m % 16 / 4, col = m % 4;
            final int at = m < 16 ? FRONT[col] : BACK[col];
            int off = Math.abs(at - angle) % 360;
            if (off > 180) off = 360 - off;
            final float rows = Math.max(0, 1 - Math.abs(r - row) / 2.2f);  // near its height
            float v = 0;
            switch (kind) {
                case PUNCH:  // a hard thump where it lands, then an ache around it
                    v = t < 130 ? 100 * near(off, 75) * (0.35f + 0.65f * rows) : 50 * near(off, 100) * left;
                    break;
                case BIG:  // all of that side, then through to the other
                    v = t < 200 ? 100 * near(off, 150) : t < 450 ? 60 * near(180 - off, 150) : 40 * left;
                    break;
                case BITE:  // two small nips
                    v = t < 90 || t > 180 && t < 270 ? 80 * near(off, 60) * Math.max(0, 1 - Math.abs(r - row) / 1.3f) : 0;
                    break;
                case FIRE: {  // licks up from below
                    final float height = 3 - Math.min(3.5f, t / 130f);
                    v = r >= height ? (35 + 55 * noise(m, step)) * Math.min(1, 1.6f * left) : 0;
                    break;
                }
                case ICE:  // a shiver everywhere
                    v = ((r + col + step) % 2 == 0 ? 55 : 12) * Math.min(1, 1.5f * left);
                    break;
                case WATER:  // a splash that runs around him from where it hits
                    v = 85 * Math.max(0, 1 - Math.abs(off - t * 0.4f) / 60) * (0.4f + 0.6f * left);
                    break;
                case SHOCK:  // sharp, here and there
                    v = noise(m, step) > 0.55f ? 100 * Math.min(1, 2 * left) : 0;
                    break;
                case GRAB:  // arms around him: tighter, then loose
                    v = (off > 50 && off < 130 ? 90 : 45) * (r == 1 || r == 2 ? 1 : 0.4f) * (t < 420 ? 0.5f + t / 840f : 2.8f * left);
                    break;
                default:
                    v = t < 180 ? 85 : 40 * left;
            }
            if (!from && kind == PUNCH) v = t < 180 ? 85 : 40 * left;
            now[VEST][m] = Math.max(now[VEST][m], Math.round(v));
        }
        final int limb = Math.round((t < 200 ? 60 : 25) * (kind == BITE ? 0.5f : 1));
        final boolean both = !from || Math.abs(angle) < 45 || Math.abs(angle) > 135, toLeft = both || angle < 0, toRight = both || angle > 0;
        if (toLeft) for (int g : new int[] {ARM_L, HAND_L, GLOVE_L}) all(g, limb);
        if (toRight) for (int g : new int[] {ARM_R, HAND_R, GLOVE_R}) all(g, limb);
        if (kind != BITE) all(HEAD, limb);
    }

    private static float near(float off, float reach) {
        return Math.min(1, Math.max(0, 1.6f * (1 - off / reach)));
    }

    private static float noise(int a, int b) {  // 0 to 1
        int h = a * 0x9E3779B1 ^ b * 0x85EBCA77;
        h ^= h >>> 15;
        h *= 0x2C1B3C6D;
        return (h >>> 16) / 65536f;
    }

    private void row(int first, int much) {  // of the vest
        for (int i = first; i < first + 4; i++) now[VEST][i] = Math.max(now[VEST][i], much);
    }

    @Override
    public void run() {
        String gear = "";
        long looked = 0;
        boolean played = false, wrong = false, felt = false, app = false;
        long hit = nativeHit(), began = -100000, tried = nativeTry(), testing = -100000;
        String told = null;
        for (int step = 0; ; step++) {
            try {
                Thread.sleep(STEP);
                long time = android.os.SystemClock.elapsedRealtime();
                if (time - looked > 2000) {  // what is connected, for the page, and for the log when it changes
                    looked = time;
                    app = (Boolean) there.invoke(player);
                    String lines = app ? lines() : "", state = app ? "Nothing connected" : "No Player app found";
                    if (!(state + lines).equals(told)) {
                        if (!app) say("bHaptics: the Player app was not found on this headset");
                        tell(state, lines);
                    }
                    told = state + lines;
                    String has = app ? gearNow() : "";
                    if (!has.equals(gear)) say("bHaptics gear: " + (has.isEmpty() ? "none connected" : has));
                    gear = has;
                }
                int s = nativeFeel(), what = s & 0x3F;
                final boolean lefty = (s & 64) != 0;  // the vacuum is in the left hand
                final int[] vacuum = lefty ? LEFT : RIGHT, other = lefty ? RIGHT : LEFT;
                float strength = (s >> 8) / 100f;
                final long last = nativeHit();
                if (last != hit) {
                    hit = last;
                    began = time;
                }
                final long wants = nativeTry();
                if (wants != tried) {
                    tried = wants;
                    testing = time;
                    say("bHaptics: test of place " + (wants & 255));
                }
                final int tests = (int) Math.min(time - testing, 100000);
                if (!app) continue;
                final int kind = Math.min((int) (hit >> 16) & 0xFF, GRAB), since = (int) Math.min(time - began, 100000);
                final boolean hurts = since < LONG[kind];
                if (tests < 2000) {  // (also with the vibration off: he asked for it)
                    if (strength <= 0) strength = 1;
                } else if (what == 0 && !hurts || strength <= 0) {
                    if (played) stopAll.invoke(player, APP);
                    played = false;
                    continue;
                }
                for (int[] m : now) Arrays.fill(m, 0);
                if (tests < 2000) {
                    test((int) wants & 255, tests);
                    what = 0;
                } else if (hurts) {
                    final int a = (int) hit & 0xFFF;
                    int angle = a - 360;
                    if (angle > 180) angle -= 360;
                    if (angle < -180) angle += 360;
                    hit(kind, a == 0 ? 0 : angle, (int) (hit >> 12) & 3, a != 0, since, step);
                } else if ((what & 16) != 0) {  // (not over a hit: it would drown where that came from)
                    all(VEST, 28);
                    for (int g : new int[] {ARM_L, ARM_R, FOOT_L, FOOT_R}) all(g, 30);
                }
                if ((what & 8) != 0) {  // a ghost pulls: the arm that holds it, and in waves down the chest
                    int beat = step % 5 < 2 ? 80 : 50;
                    for (int g : vacuum) all(g, beat);
                    for (int g : other) all(g, beat / 2);
                    row(4 * (step / 2 % 4), 50);
                } else if ((what & 4) != 0) {
                    for (int g : vacuum) all(g, 18);
                    row(16 + 4, 16);  // the Poltergust hums on his back
                    row(16 + 8, 22);
                }
                if ((what & 32) != 0) {
                    for (int g : other) all(g, 60);
                    now[VEST][8] = now[VEST][12] = 55;  // as if in his left pocket
                }
                for (int g = 0; g < now.length; g++) {
                    int most = 0;
                    int[] m = new int[now[g].length];
                    for (int i = 0; i < m.length; i++) most = Math.max(most, m[i] = Math.min(100, Math.round(now[g][i] * strength)));
                    if (most == 0) continue;
                    int r = (Integer) play.invoke(player, APP, g, LASTS, m);
                    if (!felt) {
                        felt = true;
                        say("bHaptics: first feeling sent (answer " + r + ")");
                    }
                }
                played = true;
            } catch (InterruptedException e) {
                return;
            } catch (Throwable e) {
                if (!wrong) say("bHaptics: " + (e.getCause() != null ? e.getCause() : e));
                wrong = true;
            }
        }
    }

    private String lines() throws Exception {
        StringBuilder b = new StringBuilder();
        List<?> list = (List<?>) devices.invoke(player);
        if (list == null) return "";
        for (Object d : list) {
            Class<?> c = d.getClass();
            String name = String.valueOf(c.getMethod("getDeviceName").invoke(d)).replaceAll("[^ -~]", "");
            b.append(c.getMethod("getPosition").invoke(d)).append('\t').append(c.getMethod("getBattery").invoke(d)).append('\t')
                    .append((Boolean) c.getMethod("isConnected").invoke(d) ? 1 : 0).append('\t').append(name).append('\n');
        }
        return b.toString();
    }

    private String gearNow() throws Exception {
        StringBuilder b = new StringBuilder();
        List<?> list = (List<?>) devices.invoke(player);
        if (list != null) {
            for (Object d : list) {
                Class<?> c = d.getClass();
                boolean on = (Boolean) c.getMethod("isConnected").invoke(d);
                if (b.length() > 0) b.append(", ");
                b.append(c.getMethod("getDeviceName").invoke(d)).append(" (").append(c.getMethod("getPosition").invoke(d)).append(on ? ")" : ", not connected)");
            }
        }
        return b.toString();
    }
}
