package org.windowsios.android;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/** Transient foreground entry; floating presenters and VM lifetime are owned by services. */
public final class FusionLaunchActivity extends Activity {
    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        Intent service = new Intent(this, FusionLiveService.class);
        String operation = getIntent().getStringExtra("operation");
        if ("desktop".equals(operation)) {
            stopService(service);
        } else if ("arrange".equals(operation)) {
            startService(service.setAction(FusionLiveService.ARRANGE));
        } else {
            startForegroundService(service.putExtra("hideTaskbar", getIntent().getBooleanExtra("hideTaskbar", true)));
        }
        finish();
    }
}
