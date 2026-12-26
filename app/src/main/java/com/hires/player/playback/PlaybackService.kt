package com.hires.player.playback

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationCompat
import com.hires.player.MainActivity
import com.hires.player.R
import com.hires.player.audio.NativeAudioEngine

/**
 * Foreground media playback service.
 *
 * Keeps the AAudio stream alive while the app is in the background and exposes
 * play/pause + stop controls through a media-style notification.
 */
class PlaybackService : Service() {

    companion object {
        const val ACTION_PLAY = "com.hires.player.action.PLAY"
        const val ACTION_PAUSE = "com.hires.player.action.PAUSE"
        const val ACTION_TOGGLE = "com.hires.player.action.TOGGLE"
        const val ACTION_STOP = "com.hires.player.action.STOP"

        private const val EXTRA_TITLE = "extra_title"
        private const val EXTRA_ARTIST = "extra_artist"
        private const val CHANNEL_ID = "hires_playback"
        private const val NOTIFICATION_ID = 1001

        fun playIntent(context: Context, title: String, artist: String): Intent =
            Intent(context, PlaybackService::class.java).apply {
                action = ACTION_PLAY
                putExtra(EXTRA_TITLE, title)
                putExtra(EXTRA_ARTIST, artist)
            }

        fun pauseIntent(context: Context, title: String, artist: String): Intent =
            Intent(context, PlaybackService::class.java).apply {
                action = ACTION_PAUSE
                putExtra(EXTRA_TITLE, title)
                putExtra(EXTRA_ARTIST, artist)
            }

        fun stopIntent(context: Context): Intent =
            Intent(context, PlaybackService::class.java).apply {
                action = ACTION_STOP
            }
    }

    private var isPlaying: Boolean = false
    private var currentTitle: String = "Hi-Res Player"
    private var currentArtist: String = ""
    private var isForegroundStarted: Boolean = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        ensureNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_PLAY -> {
                currentTitle = intent.getStringExtra(EXTRA_TITLE) ?: currentTitle
                currentArtist = intent.getStringExtra(EXTRA_ARTIST) ?: currentArtist
                isPlaying = true
                NativeAudioEngine.setPlaying(true)
                promoteToForeground()
            }

            ACTION_PAUSE -> {
                currentTitle = intent.getStringExtra(EXTRA_TITLE) ?: currentTitle
                currentArtist = intent.getStringExtra(EXTRA_ARTIST) ?: currentArtist
                isPlaying = false
                NativeAudioEngine.setPlaying(false)
                promoteToForeground()
            }

            ACTION_TOGGLE -> {
                isPlaying = !isPlaying
                NativeAudioEngine.setPlaying(isPlaying)
                promoteToForeground()
            }

            ACTION_STOP -> {
                stopPlaybackAndSelf()
                return START_NOT_STICKY
            }

            else -> {
                if (!isForegroundStarted) {
                    isPlaying = NativeAudioEngine.getStats().isPlaying
                    promoteToForeground()
                }
            }
        }
        return START_STICKY
    }

    override fun onTaskRemoved(rootIntent: Intent?) {
        stopPlaybackAndSelf()
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        NativeAudioEngine.setPlaying(false)
        NativeAudioEngine.stop()
        isForegroundStarted = false
        super.onDestroy()
    }

    private fun promoteToForeground() {
        val notification = buildNotification()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(
                NOTIFICATION_ID,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK
            )
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
        isForegroundStarted = true
    }

    private fun stopPlaybackAndSelf() {
        isPlaying = false
        NativeAudioEngine.setPlaying(false)
        NativeAudioEngine.stop()
        if (isForegroundStarted) {
            stopForeground(STOP_FOREGROUND_REMOVE)
            isForegroundStarted = false
        }
        stopSelf()
    }

    private fun ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val manager = getSystemService(NotificationManager::class.java) ?: return
            if (manager.getNotificationChannel(CHANNEL_ID) != null) return

            val channel = NotificationChannel(
                CHANNEL_ID,
                getString(R.string.playback_channel_name),
                NotificationManager.IMPORTANCE_LOW
            ).apply {
                description = getString(R.string.playback_channel_description)
                setShowBadge(false)
                lockscreenVisibility = Notification.VISIBILITY_PUBLIC
            }
            manager.createNotificationChannel(channel)
        }
    }

    private fun buildNotification(): Notification {
        val flags = PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE

        val contentIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
            },
            flags
        )

        val togglePendingIntent = PendingIntent.getService(
            this,
            1,
            Intent(this, PlaybackService::class.java).apply { action = ACTION_TOGGLE },
            flags
        )

        val stopPendingIntent = PendingIntent.getService(
            this,
            2,
            stopIntent(this),
            flags
        )

        val statusText = buildString {
            append(currentArtist.ifBlank { getString(R.string.app_name) })
            append(" · ")
            append(getString(if (isPlaying) R.string.playback_status_playing else R.string.playback_status_paused))
        }

        val builder = NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_hires)
            .setContentTitle(currentTitle)
            .setContentText(statusText)
            .setContentIntent(contentIntent)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setShowWhen(false)
            .setCategory(NotificationCompat.CATEGORY_TRANSPORT)
            .setVisibility(NotificationCompat.VISIBILITY_PUBLIC)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .addAction(
                if (isPlaying) android.R.drawable.ic_media_pause else android.R.drawable.ic_media_play,
                getString(if (isPlaying) R.string.action_pause else R.string.action_play),
                togglePendingIntent
            )
            .addAction(
                android.R.drawable.ic_menu_close_clear_cancel,
                getString(R.string.action_stop),
                stopPendingIntent
            )

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            builder.setForegroundServiceBehavior(NotificationCompat.FOREGROUND_SERVICE_IMMEDIATE)
        }

        return builder.build()
    }
}
