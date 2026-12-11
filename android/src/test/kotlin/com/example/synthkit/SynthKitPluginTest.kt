package com.example.synthkit

import io.flutter.embedding.engine.plugins.FlutterPlugin
import kotlin.test.Test
import kotlin.test.assertTrue

internal class SynthKitPluginTest {
    @Test
    fun synthKitPlugin_implementsFlutterPlugin() {
        assertTrue(FlutterPlugin::class.java.isAssignableFrom(SynthKitPlugin::class.java))
    }
}
