package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class ScrollDiagnosticsTest {
    @Test fun reportsGestureCountsUnitsAndPercentiles() {
        val d=ScrollDiagnostics();d.begin(0,"整格");repeat(10){d.touch()}
        d.wheel(10,0,120);d.wheel(20,120,120);d.wheel(40,0,-120);d.finish(50)
        val r=d.snapshot(60)
        assertTrue(r.contains("wheel_sends=3 units_x=120 units_y=120 units_abs=480"))
        assertTrue(r.contains("interval_p50_ms=10 interval_p95_ms=20 interval_max_ms=20 duration_ms=50"))
    }
}
