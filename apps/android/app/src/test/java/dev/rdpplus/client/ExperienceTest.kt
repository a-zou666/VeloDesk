package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
import java.io.IOException
class ExperienceTest {
    @Test fun expiredGrantAndPermissionDenialTakeDifferentPaths() {
        assertTrue(ExperienceMessages.expired(DeviceServiceException(410,"expired")))
        assertTrue(ExperienceMessages.expired(DeviceServiceException(403,"授权已失效")))
        assertFalse(ExperienceMessages.expired(DeviceServiceException(403,"没有管理权限")))
        assertFalse(ExperienceMessages.expired(DeviceServiceException(404,"未知操作")))
    }
    @Test fun grantPresentationIncludesTypeLastConnectionAndRemainingTime() {
        val text=ExperienceMessages.grantDetails("android",1700000000,1700000000+86400*3,1700000000)
        assertTrue(text.contains("Android"));assertTrue(text.contains("上次连接："));assertTrue(text.contains("剩余 3 天"))
        assertTrue(ExperienceMessages.grantDetails("",0,1,2).contains("已过期"))
        assertTrue(ExperienceMessages.grantDetails("",0,0,2).contains("有效期：未记录"))
    }
    @Test fun formattedCodesAcceptSeparatorsAndEnforceNineDigits() {
        assertEquals("123456789",DeviceCode.clean("123-456-789"));assertEquals("123 456 789",DeviceCode.format("123 456 789 000"))
        assertEquals("123 456",DeviceCode.format("a123b456"));assertEquals(5,DeviceCode.cursor(4,"123 456"))
    }
    @Test fun serverChangeRequiresIdentityChangeAndExplainsLostRecords() {
        assertFalse(ServerChange.changed("server","pin","server","pin"));assertTrue(ServerChange.changed("server","pin","other","pin"))
        assertTrue(ServerChange.warning(3).contains("退出登录，并清除 3 个常用设备"))
    }
    @Test fun technicalErrorsStayOutOfUserMessages() {
        assertEquals("无法连接服务器，请检查网络后重试",ExperienceMessages.error(IOException("secret URL")))
        assertEquals("授权已过期，请重新输入验证码连接",ExperienceMessages.error(DeviceServiceException(410,"expired")))
        for(reason in listOf("远端会话序号不一致","无效的远端显示信息","网络通道失败（ICE FAILED）","HTTP 403","输入通道已关闭","正在切换到 TCP 线路")) {
            val m=ExperienceMessages.session(reason);assertFalse(m.contains("ICE"));assertFalse(m.contains("序号"));assertFalse(m.contains("显示信息"))
            assertFalse(m.contains("HTTP"));assertFalse(m.contains("通道"));assertFalse(m.contains("TCP"))
        }
    }
    @Test fun sessionStatusDoesNotOverstateVideoFailureCause() {
        assertEquals("抗丢包线路已建立，但画面未能显示，请检查网络后重试。",
            ExperienceMessages.session(dev.rdpplus.client.rdpt.RdptPolicy.message("no_video")))
    }
    @Test fun connectionPathSettingsDescribeCandidateBasedRouting() {
        assertEquals(2, ConnectionPathPresentation.options.size)
        assertTrue(ConnectionPathPresentation.options[0].contains("自动"))
        assertTrue(ConnectionPathPresentation.options[1].contains("仅使用"))
        assertTrue(ConnectionPathPresentation.explanation.contains("IPv6"))
        assertFalse(ConnectionPathPresentation.explanation.contains("一律"))
        assertFalse(ConnectionPathPresentation.options[1].contains("最稳"))
    }
}
