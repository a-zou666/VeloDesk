package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class TouchpadContactsTest {
    @Test fun multiGestureNeverReturnsToSingleMoveOrTapBeforeNextDown() {
        val contacts=TouchpadContacts();contacts.begin()
        assertEquals(TouchpadContacts.Motion.SINGLE,contacts.move(1))
        contacts.changedPointers(2)
        assertEquals(TouchpadContacts.Motion.SCROLL,contacts.move(2))
        contacts.changedPointers(1)
        assertTrue(contacts.multi)
        assertEquals(TouchpadContacts.Motion.IGNORE,contacts.move(1))
        contacts.begin()
        assertFalse(contacts.multi)
        assertEquals(TouchpadContacts.Motion.SINGLE,contacts.move(1))
    }
    @Test fun unannouncedPointerCountChangeResetsCentroidBeforeMotion() {
        val contacts=TouchpadContacts();contacts.begin()
        assertEquals(TouchpadContacts.Motion.RESET,contacts.move(2))
        assertTrue(contacts.multi)
        assertEquals(TouchpadContacts.Motion.SCROLL,contacts.move(2))
        assertEquals(TouchpadContacts.Motion.RESET,contacts.move(3))
        assertEquals(TouchpadContacts.Motion.SCROLL,contacts.move(3))
    }
}
