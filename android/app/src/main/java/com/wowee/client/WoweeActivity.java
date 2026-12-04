package com.wowee.client;

import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Environment;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsAnimation;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.FileOutputStream;

import org.libsdl.app.SDLActivity;

/**
 * Puts the client's files where the desktop build expects to find them, then
 * hands off to SDL.
 *
 * The client reads its shaders, its interface and its expansion profiles
 * through paths relative to the working directory, which Android does not give
 * a process. So everything the APK carries is unpacked into one root, that root
 * is named in WOWEE_RESOURCE_ROOT, and main() enters it before anything else
 * runs. The layout under it is the layout of a desktop install: assets/ beside
 * Data/.
 *
 * The game data is extracted from the player's own WoW install on a PC and
 * copied into the app's own folder on the shared storage (root/Data, which a
 * PC reaches over USB as Android/data/com.wowee.client/files/Data), or
 * streamed from a server. Nothing here downloads or ships game data. Where
 * there is none, the client's own "Game data" screen says where it goes and
 * takes a streaming server (src/ui/data_folder_screen.cpp) - the app is the
 * native client from its first frame, as on iOS.
 */
public class WoweeActivity extends SDLActivity {

    private static final String TAG = "Wowee";

    // Kept in the app's preferences: the streaming server (written into the
    // client's config before every start), and a folder chosen with the
    // pre-launch screen older builds had.
    private static final String PREFS = "wowee";
    private static final String KEY_DATA_PATH = "dataPath";
    private static final String KEY_STREAM_URL = "streamUrl";
    private static final String KEY_STREAM_KEY = "streamKey";

    /** SDLActivity loads these in order; libwowee.so provides SDL_main. */
    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL3", "wowee" };
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        // Everything below has to happen before super.onCreate, which loads the
        // native library and calls into main().
        File root = getExternalFilesDir(null);
        if (root == null) {
            // No external volume mounted. filesDir always exists, and the
            // client will run from it, but the player cannot copy data in.
            Log.e(TAG, "no external files directory; falling back to internal storage");
            root = getFilesDir();
        }

        try {
            if (packagedAssetsAreStale(root)) {
                unpackAssets("assets", new File(root, "assets"));
                unpackAssets("Data", new File(root, "Data"));
                markAssetsUnpacked(root);
            }
        } catch (IOException e) {
            Log.e(TAG, "could not unpack packaged assets", e);
        }

        // The game data: root/Data beside the packaged files, as a desktop
        // install has it - or a folder an older build's pre-launch screen
        // chose, while it still holds data that can be read. With none the
        // client shows its "Game data" screen.
        File data = dataDir(root);
        if (!hasGameData(data)) {
            Log.w(TAG, "no game data in " + data.getAbsolutePath()
                    + " - copy an extraction here, or choose a streaming server in the client.");
        }

        // Warnings only by default, as on desktop. `adb shell setprop
        // log.tag.wowee INFO` is not enough: the level is the client's own, so
        // it is read from a property the same way here.
        String level = systemProperty("debug.wowee.loglevel");
        if (level != null && !level.isEmpty()) {
            setEnv("WOWEE_LOG_LEVEL", level);
        }

        setEnv("WOWEE_RESOURCE_ROOT", root.getAbsolutePath());
        setEnv("WOW_DATA_PATH", data.getAbsolutePath());
        setEnv("WOWEE_CONFIG_ROOT", new File(root, "config").getAbsolutePath());
        new File(root, "config").mkdirs();
        writeStreamChoice(new File(root, "config"));

        super.onCreate(savedInstanceState);
        watchKeyboard();
    }

    /**
     * Tells the client when the on-screen keyboard comes and goes.
     *
     * SDL 3.2 says nothing when the keyboard is put away. It notices the back
     * key, sometimes - the keyboard usually takes that itself - and not the
     * keyboard's own hide key at all; and what it answers when asked is
     * InputMethodManager.isAcceptingText(), which stays true with the keyboard
     * gone because the input connection is still open. So the chat box kept
     * the focus with nothing left to type into it. The window's IME inset is
     * what says whether a keyboard is on the screen, and it is reported from
     * every place it can change: the insets being applied, the keyboard's
     * animation finishing, and a layout pass.
     */
    private void watchKeyboard() {
        if (SDLActivity.mBrokenLibraries) return;
        final View decor = getWindow().getDecorView();
        decor.setOnApplyWindowInsetsListener((v, insets) -> {
            reportKeyboard(insets);
            // What the decor view does with no listener set.
            return v.onApplyWindowInsets(insets);
        });
        decor.setWindowInsetsAnimationCallback(new WindowInsetsAnimation.Callback(
                WindowInsetsAnimation.Callback.DISPATCH_MODE_CONTINUE_ON_SUBTREE) {
            @Override
            public WindowInsets onProgress(WindowInsets insets,
                                           java.util.List<WindowInsetsAnimation> running) {
                return insets;
            }

            @Override
            public void onEnd(WindowInsetsAnimation animation) {
                reportKeyboard(decor.getRootWindowInsets());
            }
        });
        decor.getViewTreeObserver().addOnGlobalLayoutListener(
                () -> reportKeyboard(decor.getRootWindowInsets()));
    }

    private Boolean keyboardShown = null;

    private void reportKeyboard(WindowInsets insets) {
        if (insets == null) return;
        boolean shown = insets.isVisible(WindowInsets.Type.ime());
        if (keyboardShown != null && keyboardShown == shown) return;
        keyboardShown = shown;
        Log.v(TAG, "on-screen keyboard " + (shown ? "shown" : "hidden"));
        try {
            nativeImeVisibilityChanged(shown);
        } catch (UnsatisfiedLinkError e) {
            // A libwowee.so older than this class, or one that did not load.
            Log.w(TAG, "client cannot be told about the keyboard", e);
        }
    }

    /** src/ui/android_ime.cpp. */
    private static native void nativeImeVisibilityChanged(boolean visible);

    /**
     * Keeps the session open while the client is in the background.
     *
     * Started here, in the foreground, because Android refuses a foreground
     * service started from the background - so it is already running when the
     * player leaves the app, which is when it is needed. Starting it again on
     * every resume is harmless: the service is only told to start again, and
     * it puts up the same notification.
     */
    @Override
    protected void onResume() {
        super.onResume();
        if (SDLActivity.mBrokenLibraries) return;
        try {
            startForegroundService(new Intent(this, WoweeSessionService.class));
        } catch (RuntimeException e) {
            // ForegroundServiceStartNotAllowedException among others: the
            // session then drops in the background, as it did before.
            Log.w(TAG, "could not keep the session open in the background", e);
        }
    }

    @Override
    protected void onDestroy() {
        stopService(new Intent(this, WoweeSessionService.class));
        super.onDestroy();
    }

    /** Reads a system property, so a log level can be set without a rebuild. */
    private String systemProperty(String name) {
        try {
            return (String) Class.forName("android.os.SystemProperties")
                    .getMethod("get", String.class).invoke(null, name);
        } catch (Exception e) {
            return null;
        }
    }

    /**
     * The directory the client reads as its Data. A folder chosen with an
     * older build's pre-launch screen (or its default, /sdcard/wowee), or the
     * Data folder inside it, while it holds game data the app can still read
     * - all-files access granted then is kept. Else root/Data, the app's own,
     * which needs no permission.
     */
    private File dataDir(File root) {
        String chosen = getSharedPreferences(PREFS, MODE_PRIVATE).getString(KEY_DATA_PATH, null);
        File earlier = (chosen == null || chosen.isEmpty())
                ? new File(Environment.getExternalStorageDirectory(), "wowee")
                : new File(chosen);
        if (hasGameData(earlier)) return earlier;
        File inner = new File(earlier, "Data");
        if (hasGameData(inner)) return inner;
        File own = new File(root, "Data");
        own.mkdirs();
        return own;
    }

    /**
     * A manifest at the top, or under expansions/<id>/ - which is where
     * extract_assets.sh and the asset builder put one.
     */
    private static boolean hasGameData(File dir) {
        if (new File(dir, "manifest.json").isFile()) return true;
        File[] expansions = new File(dir, "expansions").listFiles();
        if (expansions == null) return false;
        for (File e : expansions) {
            if (new File(e, "manifest.json").isFile()) return true;
        }
        return false;
    }

    /**
     * The streaming server, where the client reads it (core::getDataStream):
     * config/data_stream.txt, the address on the first line and the key on
     * the second, in the app's own storage. Removed when no server is kept,
     * so the folder is read again. The key is never logged.
     */
    private void writeStreamChoice(File config) {
        File file = new File(config, "data_stream.txt");
        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        String url = prefs.getString(KEY_STREAM_URL, null);
        if (url == null || url.isEmpty()) {
            if (file.exists() && !file.delete()) Log.w(TAG, "could not remove " + file);
            return;
        }
        String key = prefs.getString(KEY_STREAM_KEY, null);
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write((url + "\n" + (key == null ? "" : key) + "\n")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.e(TAG, "could not write " + file, e);
        }
        file.setReadable(false, false);
        file.setReadable(true, true);
    }

    /**
     * A streaming server chosen on the client's own "Game data" screen
     * (src/ui/data_folder_screen.cpp keepStream, through JNI). The client
     * writes its own config file; this keeps the same server in the
     * preferences, or the next start's writeStreamChoice would put an older
     * one back. An empty address forgets the server. Committed rather than
     * applied: the process may be closed right after.
     */
    @SuppressWarnings("unused")
    public void keepStreamChoice(String url, String key) {
        SharedPreferences.Editor e = getSharedPreferences(PREFS, MODE_PRIVATE).edit();
        if (url == null || url.isEmpty()) {
            e.remove(KEY_STREAM_URL).remove(KEY_STREAM_KEY);
        } else {
            e.putString(KEY_STREAM_URL, url).putString(KEY_STREAM_KEY, key == null ? "" : key);
        }
        e.commit();
    }

    private void setEnv(String name, String value) {
        try {
            Os.setenv(name, value, true);
        } catch (ErrnoException e) {
            Log.e(TAG, "could not set " + name, e);
        }
    }

    /**
     * True when the APK is newer than the last unpack, which is every first run
     * and every install over the top of an older build. Without this a new
     * client would keep running the shaders the old one left on disk.
     */
    private boolean packagedAssetsAreStale(File root) {
        File stamp = new File(root, ".unpacked");
        if (!stamp.isFile()) return true;
        try {
            long installed = getPackageManager()
                    .getPackageInfo(getPackageName(), 0).lastUpdateTime;
            return stamp.lastModified() < installed;
        } catch (PackageManager.NameNotFoundException e) {
            return true;
        }
    }

    private void markAssetsUnpacked(File root) throws IOException {
        File stamp = new File(root, ".unpacked");
        try (OutputStream out = new FileOutputStream(stamp)) {
            out.write('\n');
        }
    }

    /**
     * Copies an APK asset tree out to disk. Files already present are replaced,
     * because this only runs when the APK is newer than what is on disk.
     */
    private void unpackAssets(String assetPath, File dest) throws IOException {
        String[] children = getAssets().list(assetPath);
        if (children == null || children.length == 0) {
            copyAsset(assetPath, dest);
            return;
        }
        if (!dest.isDirectory() && !dest.mkdirs()) {
            throw new IOException("could not create " + dest);
        }
        for (String child : children) {
            unpackAssets(assetPath + "/" + child, new File(dest, child));
        }
    }

    private void copyAsset(String assetPath, File dest) throws IOException {
        File parent = dest.getParentFile();
        if (parent != null) parent.mkdirs();
        byte[] buffer = new byte[64 * 1024];
        try (InputStream in = getAssets().open(assetPath);
             OutputStream out = new FileOutputStream(dest)) {
            int read;
            while ((read = in.read(buffer)) != -1) out.write(buffer, 0, read);
        }
    }
}
