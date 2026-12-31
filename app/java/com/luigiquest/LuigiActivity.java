package com.luigiquest;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;
import dev.encounter.aurora.AuroraSurface;
import java.io.File;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

/** SDL's activity: loads libmain.so and runs the game. */
public class LuigiActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] {"main"};
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        return new AuroraSurface(context);
    }

    @Override
    protected void onCreate(Bundle state) {
        getExternalFilesDir(null);  // makes the folder the PC script copies the game into
        try (InputStream in = getAssets().open("pipelines.bin")) {
            Files.copy(in, new File(getFilesDir(), "pipelines.bin").toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (Exception e) {
            Log.e("LMQuest", "pipelines.bin", e);
        }
        super.onCreate(state);
        Feel.start(this);
        Saves.daily(this);
    }

    /** From the start screen (quest_setup.cpp): "backup", "restore" (asks which), or "file:" and the path of a backup. */
    public void saves(String what) {
        if (what.equals("backup")) new Thread(() -> Saves.backup(this, true)).start();
        else if (what.startsWith("file:")) new Thread(() -> Saves.restoreFile(this, new File(what.substring(5)))).start();
        else runOnUiThread(() -> Saves.ask(this));
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != Saves.REQUEST) return;
        final android.net.Uri uri = result == RESULT_OK && data != null ? data.getData() : null;
        new Thread(() -> Saves.chosen(this, uri)).start();
    }

    /** From the VR options (quest_xr.cpp): the app closes and starts again, with its start screen. */
    public void startAgain() {
        runOnUiThread(() -> {
            Intent i = new Intent(Intent.ACTION_MAIN).setClass(this, LuigiActivity.class).addCategory("com.oculus.intent.category.VR");
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(i);
            Runtime.getRuntime().exit(0);
        });
    }

    // quest_input.cpp: what the headset sends for its controllers in a flat window.
    private static native void nativeKey(int code, int source, boolean down);
    private static native void nativeMotion(int action, int source, float x, float y);

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        int code = e.getKeyCode();
        if (e.getAction() != KeyEvent.ACTION_MULTIPLE && e.getRepeatCount() == 0) {
            try {
                nativeKey(code, e.getSource(), e.getAction() == KeyEvent.ACTION_DOWN);
            } catch (UnsatisfiedLinkError x) {
                Log.w("LMQuest", "input before the game is loaded");
            }
        }
        if (code == KeyEvent.KEYCODE_BACK) return true;  // the game's B button, not "leave the app"
        return super.dispatchKeyEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        int action = e.getActionMasked();
        boolean stick = action == MotionEvent.ACTION_MOVE
                && (Math.abs(e.getAxisValue(MotionEvent.AXIS_X)) > 0.3f || Math.abs(e.getAxisValue(MotionEvent.AXIS_Y)) > 0.3f);
        try {
            if (action == MotionEvent.ACTION_SCROLL) {
                nativeMotion(action, e.getSource(), e.getAxisValue(MotionEvent.AXIS_HSCROLL), e.getAxisValue(MotionEvent.AXIS_VSCROLL));
            } else if (stick) {
                nativeMotion(action, e.getSource(), e.getAxisValue(MotionEvent.AXIS_X), e.getAxisValue(MotionEvent.AXIS_Y));
            }
        } catch (UnsatisfiedLinkError x) {
            Log.w("LMQuest", "input before the game is loaded");
        }
        return super.dispatchGenericMotionEvent(e);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (isFinishing()) System.exit(0);  // quitting closes the app completely
    }
}
