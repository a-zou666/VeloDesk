package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ButtonOwnershipAndRouterTest {
    @Test
    fun sendsDownOnFirstOwnerAndUpOnlyOnLastOwner() {
        val ownership = MouseButtonOwnership()
        assertTrue(ownership.press(0, ButtonSource.FLOATING))
        assertFalse(ownership.press(0, ButtonSource.DRAG_LOCK))
        assertTrue(ownership.isHeld(0))

        assertFalse(ownership.release(0, ButtonSource.FLOATING))
        assertTrue(ownership.isHeld(0))
        assertTrue(ownership.release(0, ButtonSource.DRAG_LOCK))
        assertFalse(ownership.isHeld(0))

        // Releasing an owner that does not hold the button is a no-op.
        assertFalse(ownership.release(0, ButtonSource.DIRECT_FALLBACK))
    }

    @Test
    fun conflictingTapIsIgnoredWhileButtonIsHeld() {
        val ownership = MouseButtonOwnership()
        assertTrue(ownership.press(0, ButtonSource.FLOATING))
        assertFalse(ownership.canTap(0, ButtonSource.TOUCHPAD_TAP))
        assertFalse(ownership.canTap(0, ButtonSource.DIRECT_FALLBACK))
        assertTrue(ownership.canTap(1, ButtonSource.TOUCHPAD_TAP))

        ownership.clear()
        assertTrue(ownership.canTap(0, ButtonSource.TOUCHPAD_TAP))
    }

    @Test
    fun routerTracksFloatingButtonAndMultiFingerViewportIndependently() {
        val router = MultiTouchRouterState(setOf(RemoteTouchRouter.Target.FLOAT_LEFT, RemoteTouchRouter.Target.FLOAT_WHEEL))

        // Finger 1 holds floating Left button.
        assertTrue(router.assign(1, RemoteTouchRouter.Target.FLOAT_LEFT, 100L))
        assertTrue(router.isSinglePointerLocked(RemoteTouchRouter.Target.FLOAT_LEFT))

        // Finger 2 touches the desktop -> VIEWPORT transitions 0 -> 1 (ACTION_DOWN).
        assertTrue(router.assign(2, RemoteTouchRouter.Target.VIEWPORT, 120L))
        // Finger 3 also touches the desktop -> VIEWPORT transitions 1 -> 2 (ACTION_POINTER_DOWN).
        assertFalse(router.assign(3, RemoteTouchRouter.Target.VIEWPORT, 140L))

        assertEquals(listOf(1), router.pointersFor(RemoteTouchRouter.Target.FLOAT_LEFT))
        assertEquals(listOf(2, 3), router.pointersFor(RemoteTouchRouter.Target.VIEWPORT))
        assertEquals(100L, router.downTimeOf(RemoteTouchRouter.Target.FLOAT_LEFT, 0L))
        assertEquals(120L, router.downTimeOf(RemoteTouchRouter.Target.VIEWPORT, 0L))

        // Lifting finger 2 leaves finger 3 active on VIEWPORT.
        assertEquals(RemoteTouchRouter.Target.VIEWPORT to false, router.remove(2))
        // Lifting finger 1 empties FLOAT_LEFT.
        assertEquals(RemoteTouchRouter.Target.FLOAT_LEFT to true, router.remove(1))
        assertFalse(router.isSinglePointerLocked(RemoteTouchRouter.Target.FLOAT_LEFT))
        // Lifting finger 3 empties VIEWPORT.
        assertEquals(RemoteTouchRouter.Target.VIEWPORT to true, router.remove(3))
        assertTrue(router.isEmpty)
        assertNull(router.remove(99))
    }

    @Test
    fun routerMissingPointerCleanupAndClearAll() {
        val router = MultiTouchRouterState(setOf(RemoteTouchRouter.Target.FLOAT_RIGHT))
        router.assign(1, RemoteTouchRouter.Target.FLOAT_RIGHT, 10L)
        router.assign(2, RemoteTouchRouter.Target.VIEWPORT, 20L)

        val dropped = router.removeMissing(setOf(2))
        assertEquals(mapOf(RemoteTouchRouter.Target.FLOAT_RIGHT to listOf(1)), dropped)
        assertEquals(listOf(RemoteTouchRouter.Target.VIEWPORT), router.clearAll())
        assertTrue(router.isEmpty)
    }
}
