package dev.rdpplus.client

import java.net.SocketTimeoutException
import java.io.InterruptedIOException
import java.io.IOException
import javax.net.ssl.SSLException

class SignalHttpException(val status: Int) : IOException("HTTP $status")

/** User messages deliberately exclude exception messages, which may contain addresses. */
object ConnectionErrors {
    fun timeout(stage: ConnectionWatchdog.Stage): String = when (stage) {
        ConnectionWatchdog.Stage.ICE_CONFIG -> "连接服务响应超时，请检查手机网络后重试"
        ConnectionWatchdog.Stage.GATHERING -> "网络准备超时，请检查手机网络后重试"
        ConnectionWatchdog.Stage.OFFER -> "发送连接请求超时，请检查手机和电脑的网络"
        ConnectionWatchdog.Stage.ANSWER -> "等待电脑应答超时，请确认电脑端已启动并联网"
        ConnectionWatchdog.Stage.ICE -> "网络连接建立超时，请重试或更换网络"
        ConnectionWatchdog.Stage.INPUT -> "电脑响应超时，请重新连接"
    }
    fun http(status: Int): String = when (status) {
        409 -> "电脑正被另一台设备使用（如平板），请先在那台设备上断开"
        401, 403 -> "连接验证失败，请在电脑端查看最新验证码后重试"
        404, 410 -> "电脑端连接已失效，请在电脑端查看最新验证码后重试"
        429 -> "连接请求太频繁，请稍后再试"
        in 500..599 -> "连接服务暂时出错，请稍后重试"
        else -> "电脑端拒绝了连接请求，请确认电脑已开启远程协助"
    }
    fun exception(error: Exception, stage: ConnectionWatchdog.Stage): String = when (error) {
        is SignalHttpException -> http(error.status)
        is SocketTimeoutException -> timeout(stage)
        is SSLException -> "安全连接验证失败，请在电脑端查看最新验证码后重试"
        is InterruptedIOException -> "连接请求已取消"
        is IOException -> "无法连接电脑，请检查手机和电脑的网络后重试"
        else -> "电脑端返回的连接信息无效，请在电脑端查看最新验证码后重试"
    }
}
