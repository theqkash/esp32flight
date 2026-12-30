package pl.theqkash.apkflight;

import android.graphics.Point;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

public class ApkFlightActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "main" };
    }

    /* Before Android 11, hide the bars before SDL's surface is created. SDL
     * only does it once the native window opens, which resizes a live surface;
     * on some PowerVR tablets (Fire HD 6, Android 7.1) the screen then stays
     * black although the app renders normally. */
    @SuppressWarnings("deprecation")
    private void hideBarsLegacy() {
        getWindow().getDecorView().setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_FORCE_NOT_FULLSCREEN);
    }

    /* The bars also come back for a moment whenever the app returns to the
     * front. Keep the surface's buffers at the full (landscape) screen size so
     * that never resizes them; in split screen follow the layout as usual. */
    private void pinSurfaceSize(boolean multiWindow) {
        if (mSurface == null) {
            return;
        }
        if (multiWindow) {
            mSurface.getHolder().setSizeFromLayout();
            return;
        }
        Point p = new Point();
        getWindowManager().getDefaultDisplay().getRealSize(p);
        mSurface.getHolder().setFixedSize(Math.max(p.x, p.y), Math.min(p.x, p.y));
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onMultiWindowModeChanged(boolean multiWindow) {
        super.onMultiWindowModeChanged(multiWindow);
        if (Build.VERSION.SDK_INT < 30) {
            pinSurfaceSize(multiWindow);
        }
    }

    /* Unlocking the screen can leave the bars showing. Setting the same flags
     * again is a no-op, so drop them and hide the bars afresh a moment later. */
    @Override
    @SuppressWarnings("deprecation")
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus && Build.VERSION.SDK_INT < 30) {
            final View decor = getWindow().getDecorView();
            decor.postDelayed(new Runnable() {
                @Override
                public void run() {
                    decor.setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
                    getWindow().clearFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
                    decor.post(new Runnable() {
                        @Override
                        public void run() {
                            hideBarsLegacy();
                        }
                    });
                }
            }, 500);
        }
    }

    /* True edge-to-edge: SDL's legacy immersive flags don't always reclaim
     * the status-bar/taskbar strip on Android 11+ (the surface kept a dead
     * band at the top on tablets). Draw behind all bars and hide them with
     * the modern insets API; cutout area included. */
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (Build.VERSION.SDK_INT < 30) {
            hideBarsLegacy();
            pinSurfaceSize(false);
        }
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= 30
                ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(lp);
        }
        if (Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
            WindowInsetsController ic = getWindow().getInsetsController();
            if (ic != null) {
                ic.hide(WindowInsets.Type.systemBars());
                ic.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        }
    }
}
