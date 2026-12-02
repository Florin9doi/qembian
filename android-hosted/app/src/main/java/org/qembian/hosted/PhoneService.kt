// PhoneService.kt: the foreground service that holds the running phone (a lifecycle aid, not an exemption from the
// phantom process killer: plan.md M2). It starts the boot and stops itself when the phone program ends.
package org.qembian.hosted

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.IBinder

class PhoneService : Service() {
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel("phone", "Running phone", NotificationManager.IMPORTANCE_LOW))
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE)
        val n = Notification.Builder(this, "phone")
            .setContentTitle("Nokia 808 running")
            .setContentText("Symbian on the hosted kernel")
            .setSmallIcon(R.drawable.ic_app)
            .setContentIntent(open)
            .setOngoing(true)
            .build()
        startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
        if (intent?.action == ACTION_BOOT && Phone.state != Phone.State.RUNNING) {
            val e = Engines.choose(DeviceFacts.engineFacts(this), intent.getStringExtra(EXTRA_ENGINE))
            val err = Phone.start(this, MainActivity.firmware(this), Phone.Mode.BOOT, e)
            if (err != null) { stopSelf(); return START_NOT_STICKY }
        }
        Thread({
            while (Phone.state == Phone.State.RUNNING) Thread.sleep(500)
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
        }, "phone-service-watch").start()
        return START_NOT_STICKY
    }

    companion object {
        const val ACTION_BOOT = "org.qembian.hosted.BOOT"
        const val EXTRA_ENGINE = "engine"       // the engine the start screen chose (Engine.id)
    }
}
