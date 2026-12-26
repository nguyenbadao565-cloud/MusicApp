package com.hires.player

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.viewModels
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.hires.player.playback.PlaybackService
import com.hires.player.ui.PlayerScreen
import com.hires.player.ui.PlayerViewModel
import com.hires.player.ui.theme.HiResPlayerTheme
import kotlinx.coroutines.launch

class MainActivity : ComponentActivity() {

    private val playerViewModel: PlayerViewModel by viewModels()
    private var playbackServiceRequested = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent {
            HiResPlayerTheme {
                PlayerScreen(viewModel = playerViewModel)
            }
        }
        observePlaybackForService()
    }

    /**
     * Bridges UI playback state to [PlaybackService] so the AAudio stream
     * keeps running as a foreground media playback service.
     */
    private fun observePlaybackForService() {
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                playerViewModel.uiState.collect { state ->
                    val title = state.currentTrack.title
                    val artist = state.currentTrack.artist
                    if (state.isPlaying) {
                        playbackServiceRequested = true
                        ContextCompat.startForegroundService(
                            this@MainActivity,
                            PlaybackService.playIntent(this@MainActivity, title, artist)
                        )
                    } else if (playbackServiceRequested && state.engineStarted) {
                        startService(
                            PlaybackService.pauseIntent(this@MainActivity, title, artist)
                        )
                    }
                }
            }
        }
    }
}
