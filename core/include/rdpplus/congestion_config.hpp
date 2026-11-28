#pragma once
namespace rdpplus {
// Sender configuration. Local synthetic fixtures may vary these before factory
// creation to compare policies; production has no runtime override/extra UI.
inline int min_bitrate_bps=400000;
inline const char* congestion_trials=
    "WebRTC-FlexFEC-03/Enabled/WebRTC-FlexFEC-03-Advertised/Enabled/WebRTC-Bwe-LossBasedBweV2/Enabled:true,CandidateFactors:1.5|1|0.5,MaxIncreaseFactor:3,DelayedIncreaseWindow:100ms,BwRampupUpperBoundFactor:2,BwRampupUpperBoundInHoldFactor:2/WebRTC-BweRapidRecoveryExperiment/Enabled/WebRTC-Bwe-ProbingConfiguration/alr_interval:1s,alr_scale:2,loss_limited_scale:2/WebRTC-ProtectionOverheadRateThreshold/0.25/";
}
