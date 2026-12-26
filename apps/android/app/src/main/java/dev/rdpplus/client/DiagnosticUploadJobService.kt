package dev.rdpplus.client

import android.app.job.JobInfo
import android.app.job.JobParameters
import android.app.job.JobScheduler
import android.app.job.JobService
import android.content.ComponentName
import android.content.Context
import java.util.concurrent.Executors
import java.util.concurrent.Future

class DiagnosticUploadJobService : JobService() {
    private val executor = Executors.newSingleThreadExecutor()
    @Volatile private var running: Future<*>? = null
    @Volatile private var pending = false

    override fun onStartJob(params: JobParameters): Boolean {
        pending = true
        running = executor.submit {
            var retry = false
            try {
                val profile = DeviceAccount(applicationContext).read()
                val config = profile.optJSONObject("config")
                val server = config?.optString("server").orEmpty()
                val pin = config?.optString("pin").orEmpty()
                val token = profile.optString("token").takeIf { it.isNotBlank() }
                if (server.isNotBlank() && pin.isNotBlank() && token != null) {
                    val result = ManualDiagnosticUpload.uploadNow(applicationContext, server, pin,
                        deviceName = android.os.Build.MODEL)
                    retry = !result.ok && result.message.contains("后台补传")
                }
            } catch (error: AccountStorageException) {
                android.util.Log.w("VeloDeskDiagnostics", "DIAGNOSTICS_ACCOUNT_LOCKED")
            } catch (error: Exception) {
                android.util.Log.w("VeloDeskDiagnostics", "DIAGNOSTICS_JOB_ERROR type=" + error.javaClass.simpleName)
                retry = true
            }
            finally { pending = false; jobFinished(params, retry) }
        }
        return true
    }

    override fun onStopJob(params: JobParameters): Boolean {
        running?.cancel(true)
        running = null
        return pending
    }

    override fun onDestroy() { executor.shutdownNow(); super.onDestroy() }

    companion object {
        private const val JOB_ID = 0xD1A6
        @JvmStatic fun schedule(context: Context) {
            val scheduler = context.getSystemService(Context.JOB_SCHEDULER_SERVICE) as? JobScheduler ?: return
            if (scheduler.allPendingJobs.any { it.id == JOB_ID }) return
            scheduler.schedule(JobInfo.Builder(JOB_ID, ComponentName(context, DiagnosticUploadJobService::class.java))
                .setRequiredNetworkType(JobInfo.NETWORK_TYPE_ANY)
                .setBackoffCriteria(10_000L, JobInfo.BACKOFF_POLICY_EXPONENTIAL)
                .setPersisted(false).build())
        }
    }
}
