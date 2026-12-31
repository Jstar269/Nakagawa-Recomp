// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* Direct save states (#2146, #2172): when one is taken, what it holds and how it is loaded. The
 * rules are in state_direct.h. */

#include "state_direct.h"
#include "ace.h"
#include "ge_shared.h"
#include "iso.h"
#include "nkstate.h"
#include "replay_checkpoint.h"
#include "stale_code.h"

/* A request that waits says so after this many VBLANKs, and again after each so many more. */
#define DIRECT_STATE_FIRST_WAIT_LINE 60u
#define DIRECT_STATE_NEXT_WAIT_LINE 600u
/* A whole state that turned out not to be one (NKSTATE_NOT_HELD) takes time to make: tried again after 12
 * VBLANKs, then after twice as many each time, and refused after this many tries. */
#define DIRECT_STATE_HELD_TRIES 4u

static SrDirectStateConfig s_config;

/* ---- what the program may have called ------------------------------------------------------- */

/* The imports whose handlers change nothing but state a segment holds (k_exporters) or a refusal names.
 * Adding one is a claim about every line its handler runs;
 * an import that is not here refuses the state by name. */
static const uint32_t k_held_imports[] = {
    0x0e20f177u, /* sceDisplaySetMode */
    0x289d82feu, /* sceDisplaySetFrameBuf */
    0xeeda2e54u, /* sceDisplayGetFrameBuf */
    0xdea197d4u, /* sceDisplayGetMode */
    0x984c27e7u, /* sceDisplayWaitVblankStart */
    0x36cdfadeu, /* sceDisplayWaitVblank */
    0x9c6eaad7u, /* sceDisplayGetVcount */
    0xdba6c4c4u, /* sceDisplayGetFramePerSec */
    0x4d4e10ecu, /* sceDisplayIsVblank */
    0x773dd3a3u, /* sceDisplayGetCurrentHcount */
    0x210eab3au, /* sceDisplayGetAccumulatedHcount */
    0xab49e76au, /* sceGeListEnQueue */
    0x03444eb4u, /* sceGeListSync */
    0xb287bd61u, /* sceGeDrawSync */
    0xe0d68148u, /* sceGeListUpdateStallAddr */
    0xe47e40e4u, /* sceGeEdramGetAddr */
    0x1f6752adu, /* sceGeEdramGetSize */
    0x446d8de6u, /* sceKernelCreateThread */
    0xf475845du, /* sceKernelStartThread */
    0xaa73c935u, /* sceKernelExitThread */
    0xceadeb47u, /* sceKernelDelayThread */
    0x293b45b8u, /* sceKernelGetThreadId */
    0x94aa61eeu, /* sceKernelGetThreadCurrentPriority */
    0x369ed59du, /* sceKernelGetSystemTimeLow */
    0x82bc5777u, /* sceKernelGetSystemTimeWide */
    0x6a2774f3u, /* sceCtrlSetSamplingCycle */
    0x1f4011e6u, /* sceCtrlSetSamplingMode */
    0x3a622550u, /* sceCtrlPeekBufferPositive */
    0x1f803938u, /* sceCtrlReadBufferPositive */
    0x809ce29bu, /* sceKernelExitDeleteThread */
    0x9fa03cd3u, /* sceKernelDeleteThread */
    0x616403bau, /* sceKernelTerminateThread */
    0x383f7bccu, /* sceKernelTerminateDeleteThread */
    0x9ace131eu, /* sceKernelSleepThread */
    0x82826f70u, /* sceKernelSleepThreadCB */
    0xd59ead2fu, /* sceKernelWakeupThread */
    0xfccfad26u, /* sceKernelCancelWakeupThread */
    0x68da9e36u, /* sceKernelDelayThreadCB */
    0xbd123d9eu, /* sceKernelDelaySysClockThread */
    0x1181e963u, /* sceKernelDelaySysClockThreadCB */
    0x9944f31fu, /* sceKernelSuspendThread */
    0x75156e8fu, /* sceKernelResumeThread */
    0x2c34e053u, /* sceKernelReleaseWaitThread */
    0x71bc9871u, /* sceKernelChangeThreadPriority */
    0xea748e31u, /* sceKernelChangeCurrentThreadAttr */
    0x3b183e26u, /* sceKernelGetThreadExitStatus */
    0x17c1684eu, /* sceKernelReferThreadStatus */
    0xffc36a14u, /* sceKernelReferThreadRunStatus */
    0xd13bde95u, /* sceKernelCheckThreadStack */
    0x52089ca1u, /* sceKernelGetThreadStackFreeSize */
    0xd6da4ba1u, /* sceKernelCreateSema */
    0x28b6489cu, /* sceKernelDeleteSema */
    0x3f53e640u, /* sceKernelSignalSema */
    0x4e3a1105u, /* sceKernelWaitSema */
    0x6d212bacu, /* sceKernelWaitSemaCB */
    0x58b1f937u, /* sceKernelPollSema */
    0x8ffdf9a2u, /* sceKernelCancelSema */
    0xbc6febc5u, /* sceKernelReferSemaStatus */
    0x278c0df5u, /* sceKernelWaitThreadEnd */
    0x840e8133u, /* sceKernelWaitThreadEndCB */
    0xe81caf8fu, /* sceKernelCreateCallback */
    0xedba5844u, /* sceKernelDeleteCallback */
    0xc11ba8c4u, /* sceKernelNotifyCallback */
    0x349d6d6cu, /* sceKernelCheckCallback */
    0xba4051d6u, /* sceKernelCancelCallback */
    0x2a3d44ffu, /* sceKernelGetCallbackCount */
    0x730ed8bcu, /* sceKernelReferCallbackStatus */
    0x4ac57943u, /* sceKernelRegisterExitCallback */
    0x55c20a00u, /* sceKernelCreateEventFlag */
    0xef9e4c70u, /* sceKernelDeleteEventFlag */
    0x1fb15a32u, /* sceKernelSetEventFlag */
    0x812346e4u, /* sceKernelClearEventFlag */
    0xcd203292u, /* sceKernelCancelEventFlag */
    0x30fd48f0u, /* sceKernelPollEventFlag */
    0x402fcf22u, /* sceKernelWaitEventFlag */
    0x328c546au, /* sceKernelWaitEventFlagCB */
    0xa66b0120u, /* sceKernelReferEventFlagStatus */
    0x7c0dc2a0u, /* sceKernelCreateMsgPipe */
    0xf0b7da1cu, /* sceKernelDeleteMsgPipe */
    0x349b864du, /* sceKernelCancelMsgPipe */
    0x876dbfadu, /* sceKernelSendMsgPipe */
    0x7c41f2c2u, /* sceKernelSendMsgPipeCB */
    0x884c9f90u, /* sceKernelTrySendMsgPipe */
    0x74829b76u, /* sceKernelReceiveMsgPipe */
    0xfbfa697du, /* sceKernelReceiveMsgPipeCB */
    0xdf52098fu, /* sceKernelTryReceiveMsgPipe */
    0x33be4024u, /* sceKernelReferMsgPipeStatus */
    0x5ec81c55u, /* sceAudioChReserve */
    0x6fc46853u, /* sceAudioChRelease */
    0x136caf51u, /* sceAudioOutputBlocking */
    0x13f592bcu, /* sceAudioOutputPannedBlocking */
    0x8c1009b2u, /* sceAudioOutput */
    0xe2d56b2du, /* sceAudioOutputPanned */
    0x95fd0c2du, /* sceAudioChangeChannelConfig */
    0xb011922fu, /* sceAudioGetChannelRestLength */
    0xe9d97901u, /* sceAudioGetChannelRestLen */
    0xb7e1d8e7u, /* sceAudioChangeChannelVolume */
    0xcb2e439eu, /* sceAudioSetChannelDataLen */
    0x38553111u, /* sceAudioSRCChReserve */
    0x5c37c0aeu, /* sceAudioSRCChRelease */
    0xe0727056u, /* sceAudioSRCOutputBlocking */
    0x03b6807du, /* sceVaudioChReserve */
    0x67585dfdu, /* sceVaudioChRelease */
    0x8986295eu, /* sceVaudioOutputBlocking */
    0x01562ba3u, /* sceAudioOutput2Reserve */
    0x2d53f36eu, /* sceAudioOutput2OutputBlocking */
    0x43196845u, /* sceAudioOutput2Release */
    0x63f2889cu, /* sceAudioOutput2ChangeLength */
    0x647cef33u, /* sceAudioOutput2GetRestSample */
    0x68a46b95u, /* __sceSasGetEndFlag */
    0xa3589d81u, /* __sceSasCore */
    0x50a14dfcu, /* __sceSasCoreWithMix */
    0x76f01acau, /* __sceSasSetKeyOn */
    0xa0cf2fa4u, /* __sceSasSetKeyOff */
    0x42778a9fu, /* __sceSasInit */
    0x99944089u, /* __sceSasSetVoice */
    0xad84d37fu, /* __sceSasSetPitch */
    0x440ca7d8u, /* __sceSasSetVolume */
    0x019b25ebu, /* __sceSasSetADSR */
    0x9ec3676au, /* __sceSasSetADSRmode */
    0x33d4ab37u, /* __sceSasRevType */
    0x74ae582au, /* __sceSasGetEnvelopeHeight */
    0x267a6dd2u, /* __sceSasRevParam */
    0x2c8e6ab3u, /* __sceSasGetPauseFlag */
    0x5f9529f6u, /* __sceSasSetSL */
    0x787d04d5u, /* __sceSasSetPause */
    0xb7660a23u, /* __sceSasSetNoise */
    0xcbcd4f79u, /* __sceSasSetSimpleADSR */
    0xd5a229c9u, /* __sceSasRevEVOL */
    0xf983b186u, /* __sceSasRevVON */
    0xe175ef66u, /* __sceSasGetOutputmode */
    0xe855bf76u, /* __sceSasSetOutputmode */
    0xd1e0a01eu, /* __sceSasSetGrain */
    0xbd11b7c2u, /* __sceSasGetGrain */
    0xd5ebbbcdu, /* __sceSasSetSteepWave */
    0xa232cbe6u, /* __sceSasSetTrianglarWave */
    0xe1cd9561u, /* __sceSasSetVoicePCM */
    0x07f58c24u, /* __sceSasGetAllEnvelopeHeights */
    0x3fc9ae6au, /* sceKernelDevkitVersion */
    0x50f61d8au, /* sceKernelFreeMemoryBlock */
    0xdb83a952u, /* sceKernelGetMemoryBlockAddr */
    0xfe707fdfu, /* sceKernelAllocMemoryBlock */
    0x342061e5u, /* sceKernelSetCompiledSdkVersion370 */
    0x315ad3a0u, /* sceKernelSetCompiledSdkVersion380_390 */
    0x237dbd4fu, /* sceKernelAllocPartitionMemory */
    0x9d9a5ba1u, /* sceKernelGetBlockHeadAddr */
    0xb6d61d02u, /* sceKernelFreePartitionMemory */
    0xf919f628u, /* sceKernelTotalFreeMemSize */
    0xa291f107u, /* sceKernelMaxFreeMemSize */
    0x8daff657u, /* sceKernelCreateTlspl */
    0x32bf938eu, /* sceKernelDeleteTlspl */
    0x4a719fb2u, /* sceKernelFreeTlspl */
    0x721067f3u, /* sceKernelReferTlsplStatus */
    0xfa835cdeu, /* sceKernelGetTlsAddr */
    0xc07bb470u, /* sceKernelCreateFpl */
    0xd979e9bfu, /* sceKernelAllocateFpl */
    0xe7282cb6u, /* sceKernelAllocateFplCB */
    0xf6414a71u, /* sceKernelFreeFpl */
    0x623ae665u, /* sceKernelTryAllocateFpl */
    0xed1410e0u, /* sceKernelDeleteFpl */
    0xd8199e4cu, /* sceKernelReferFplStatus */
    0x56c039b5u, /* sceKernelCreateVpl */
    0x89b3d48cu, /* sceKernelDeleteVpl */
    0xaf36d708u, /* sceKernelTryAllocateVpl */
    0xbed27435u, /* sceKernelAllocateVpl */
    0xec0a693fu, /* sceKernelAllocateVplCB */
    0xb736e9ffu, /* sceKernelFreeVpl */
    0x39810265u, /* sceKernelReferVplStatus */
    0x3e0271d3u, /* sceKernelVolatileMemLock */
    0xa14f40b2u, /* sceKernelVolatileMemTryLock */
    0xa569e425u, /* sceKernelVolatileMemUnlock */
    0x7591c7dbu, /* sceKernelSetCompiledSdkVersion */
    0x35669d4cu, /* sceKernelSetCompiledSdkVersion600_602 */
    0x91de343cu, /* sceKernelSetCompiledSdkVersion500_505 */
    0xebd5c3e6u, /* sceKernelSetCompiledSdkVersion395 */
    0x358ca1bbu, /* sceKernelSetCompiledSdkVersion606 */
    0xf77d77cbu, /* sceKernelSetCompilerVersion */
    0x1b4217bcu, /* sceKernelSetCompiledSdkVersion603_605 */
    0x23c31ffeu, /* scePowerVolatileMemLock */
    0xfa97a599u, /* scePowerVolatileMemTryLock */
    0xb3edd801u, /* scePowerVolatileMemUnlock */
    0x109f50bcu, /* sceIoOpen */
    0x779103a0u, /* sceIoRename */
    0x68963324u, /* sceIoLseek32 */
    0x27eb27b8u, /* sceIoLseek */
    0x63632449u, /* sceIoIoctl */
    0x810c4bc3u, /* sceIoClose */
    0xace946e8u, /* sceIoGetstat */
    0xb29ddf9cu, /* sceIoDopen */
    0xe3eb004cu, /* sceIoDread */
    0xeb092469u, /* sceIoDclose */
    0x89aa9906u, /* sceIoOpenAsync */
    0xa0b5a7c2u, /* sceIoReadAsync */
    0x71b19e77u, /* sceIoLseekAsync */
    0x3251ea56u, /* sceIoPollAsync */
    0xff5940b6u, /* sceIoCloseAsync */
    0x0facab19u, /* sceIoWriteAsync */
    0x1117c65fu, /* sceIoRmdir */
    0x55f4717du, /* sceIoChdir */
    0xb293727fu, /* sceIoChangeAsyncPriority */
    0x1b385d8fu, /* sceIoLseek32Async */
    0xab96437fu, /* sceIoSync */
    0xb8a740f4u, /* sceIoChstat */
    0xe95a012bu, /* sceIoIoctlAsync */
    0xcb05f8d6u, /* sceIoGetAsyncStat */
    0xa12a0514u, /* sceIoSetAsyncCallback */
    0x54f5fb11u, /* sceIoDevctl */
    0x06a70004u, /* sceIoMkdir */
    0xf27a9c51u, /* sceIoRemove */
    0xb2a628c1u, /* sceIoAssign */
    0x6d08a871u, /* sceIoUnassign */
    0x6a638d83u, /* sceIoRead */
    0x42ec03acu, /* sceIoWrite */
    0xe23eec33u, /* sceIoWaitAsync */
    0x35dbd746u, /* sceIoWaitAsyncCB */
    0xc6183d47u, /* sceUmdActivate */
    0xe83742bau, /* sceUmdDeactivate */
    0x6b4a146cu, /* sceUmdGetDriveStat */
    0xaee7404du, /* sceUmdRegisterUMDCallBack */
    0xbd2bde07u, /* sceUmdUnRegisterUMDCallBack */
    0x87533940u, /* sceUmdReplaceProhibit */
    0xcbe9f02au, /* sceUmdReplacePermit */
    0x340b7686u, /* sceUmdGetDiscInfo */
    0x46ebb729u, /* sceUmdCheckMedium */
    0x20628e6fu, /* sceUmdGetErrorStat */
    0x8ef08fceu, /* sceUmdWaitDriveStat */
    0x56202973u, /* sceUmdWaitDriveStatWithTimer */
    0x4a9e5e29u, /* sceUmdWaitDriveStatCB */
    0x6af9b50au, /* sceUmdCancelWaitDriveStat */
    0x7a20e7afu, /* sceAtracSetDataAndGetID */
    0x61eb33f5u, /* sceAtracReleaseAtracID */
    0x6a8c3cd5u, /* sceAtracDecodeData */
    0x9ae849a7u, /* sceAtracGetRemainFrame */
    0x5d268707u, /* sceAtracGetStreamDataInfo */
    0x7db31251u, /* sceAtracAddStreamData */
    0xe23e3a35u, /* sceAtracGetNextDecodePosition */
    0xa2bba8beu, /* sceAtracGetSoundSample */
    0xfaa4f89bu, /* sceAtracGetLoopStatus */
    0x868120b5u, /* sceAtracSetLoopNum */
    0x644e5607u, /* sceAtracResetPlayPosition */
    0x132f1ecau, /* sceAtracReinit */
    0x0fae370eu, /* sceAtracSetHalfwayBufferAndGetID */
    0x3f6e26b5u, /* sceAtracSetHalfwayBuffer */
    0x0e2a73abu, /* sceAtracSetData */
    0x780f88d1u, /* sceAtracGetAtracID */
    0x2dd3e298u, /* sceAtracGetBufferInfoForResetting */
    0xca3ca3d2u, /* sceAtracGetBufferInfoForReseting */
    0x31668baau, /* sceAtracGetChannel */
    0x36faabfbu, /* sceAtracGetNextSample */
    0xa554a158u, /* sceAtracGetBitrate */
    0xb3b5d042u, /* sceAtracGetOutputChannel */
    0xd6a5f2f7u, /* sceAtracGetMaxSample */
    0x5622b7c1u, /* sceAtracSetAA3DataAndGetID */
    0x5dd66588u, /* sceAtracSetAA3HalfwayBufferAndGetID */
    0x472e3825u, /* sceAtracSetMOutDataAndGetID */
    0x5cf9d852u, /* sceAtracSetMOutHalfwayBuffer */
    0x9cd7de03u, /* sceAtracSetMOutHalfwayBufferAndGetID */
    0xf6837a1au, /* sceAtracSetMOutData */
    0x83bf7afdu, /* sceAtracSetSecondBuffer */
    0x83e85ea0u, /* sceAtracGetSecondBufferInfo */
    0xd5c28cc0u, /* sceAtracEndEntry */
    0xeca32a99u, /* sceAtracIsSecondBufferNeeded */
    0xe88f759bu, /* sceAtracGetInternalErrorInfo */
    0x231fc6b7u, /* _sceAtracGetContextAddress */
    0x8125221du, /* sceKernelCreateMbx */
    0x86255adau, /* sceKernelDeleteMbx */
    0xe9b3061eu, /* sceKernelSendMbx */
    0x18260574u, /* sceKernelReceiveMbx */
    0xf3986382u, /* sceKernelReceiveMbxCB */
    0x0d81716au, /* sceKernelPollMbx */
    0x87d4dd36u, /* sceKernelCancelReceiveMbx */
    0xa8e8c846u, /* sceKernelReferMbxStatus */
    0x60107536u, /* sceKernelDeleteLwMutex */
    0x7cff8cf3u, /* _sceKernelLockLwMutex */
    0x31327f19u, /* _sceKernelLockLwMutexCB */
    0xdc692ee3u, /* sceKernelTryLockLwMutex */
    0x37431849u, /* sceKernelTryLockLwMutex_600 */
    0x71040d5cu, /* _sceKernelTryLockLwMutex */
    0x15b6446bu, /* sceKernelUnlockLwMutex */
    0xbeed3a47u, /* _sceKernelUnlockLwMutex */
    0xb7d098c6u, /* sceKernelCreateMutex */
    0xf8170fbeu, /* sceKernelDeleteMutex */
    0xb011b11fu, /* sceKernelLockMutex */
    0x5bf4dd27u, /* sceKernelLockMutexCB */
    0x0ddcd2c9u, /* sceKernelTryLockMutex */
    0x6b30100fu, /* sceKernelUnlockMutex */
    0x87d9223cu, /* sceKernelCancelMutex */
    0xa9c2cb9au, /* sceKernelReferMutexStatus */
    0x19cff145u, /* sceKernelCreateLwMutex */
    0xbea46419u, /* sceKernelLockLwMutex */
    0x1fc64e09u, /* sceKernelLockLwMutexCB */
    0xc1734599u, /* sceKernelReferLwMutexStatus */
    0x4c145944u, /* sceKernelReferLwMutexStatusByID */
    0x27c4594cu, /* sceRtcGetTime_t */
    0x42842c77u, /* sceRtcTickAddYears */
    0xc41c2853u, /* sceRtcGetTickResolution */
    0x6ff40accu, /* sceRtcGetTick */
    0x7ed29e40u, /* sceRtcSetTick */
    0xfb3b18cdu, /* sceRtcRegisterCallback */
    0x6a676d2du, /* sceRtcUnregisterCallback */
    0xcf561893u, /* sceRtcGetWin32FileTime */
    0xe1c93e47u, /* sceRtcGetTime64_t */
    0x4cfa57b0u, /* sceRtcGetCurrentClock */
    0xe7c27d1bu, /* sceRtcGetCurrentClockLocalTime */
    0x3f7ad767u, /* sceRtcGetCurrentTick */
    0x34885e0du, /* sceRtcConvertUtcToLocalTime */
    0x779242a2u, /* sceRtcConvertLocalTimeToUTC */
    0x7de6711bu, /* sceRtcFormatRFC2822LocalTime */
    0xf2a4afe5u, /* sceRtcTickAddSeconds */
    0x26d25a5du, /* sceRtcTickAddMicroseconds */
    0xe51b4b7au, /* sceRtcTickAddDays */
    0xe6605bcau, /* sceRtcTickAddMinutes */
    0x26d7a24au, /* sceRtcTickAddHours */
    0xcf3a2ca8u, /* sceRtcTickAddWeeks */
    0x57726bc1u, /* sceRtcGetDayOfWeek */
    0x4b1b5e82u, /* sceRtcCheckValid */
    0xba6b92e2u, /* sceKernelSysClock2USec */
    0x110dec9au, /* sceKernelUSec2SysClock */
    0xdb738f35u, /* sceKernelGetSystemTime */
    0x91e4f6a7u, /* sceKernelLibcClock */
    0x27cc57f0u, /* sceKernelLibcTime */
    0x71ec4271u, /* sceKernelLibcGettimeofday */
    0xe1619d7cu, /* sceKernelSysClock2USecWide */
    0xc8cd158cu, /* sceKernelUSec2SysClockWide */
    0x34f9c463u, /* scePowerGetPllClockFrequencyInt */
    0xfdb5bfe9u, /* scePowerGetCpuClockFrequencyInt */
    0xfee03a2fu, /* scePowerGetCpuClockFrequency */
    0x478fe6f5u, /* scePowerGetBusClockFrequency */
    0xbd681969u, /* scePowerGetBusClockFrequencyInt */
    0xea382a27u, /* scePowerGetPllClockFrequencyFloat */
    0xb1a52c83u, /* scePowerGetCpuClockFrequencyFloat */
    0x9badb3ebu, /* scePowerGetBusClockFrequencyFloat */
    0x737486f2u, /* scePowerSetClockFrequency */
    0xebd177d6u, /* scePowerSetClockFrequency350 */
    0x469989adu, /* scePowerSetClockFrequency630 */
    0x843fbf43u, /* scePowerSetCpuClockFrequency */
    0xb8d7b3fbu, /* scePowerSetBusClockFrequency */
    0xd3075926u, /* scePowerIsLowBattery */
    0xeadb1bd7u, /* sceKernelPowerLock */
    0x3aee7261u, /* sceKernelPowerUnlock */
    0x090ccb3fu, /* sceKernelPowerTick */
    0x04b7766eu, /* scePowerRegisterCallback */
    0xdfa8baf8u, /* scePowerUnregisterCallback */
    0x2085d15du, /* scePowerGetBatteryLifePercent */
    0x1e490401u, /* scePowerIsBatteryCharging */
    0x0afd0d8bu, /* scePowerIsBatteryExist */
    0x87440f5eu, /* scePowerIsPowerOnline */
    0xb4432bc8u, /* scePowerGetBatteryChargingStatus */
    0x8efb3fa2u, /* scePowerGetBatteryLifeTime */
    0xa85880d0u, /* scePowerCheckWlanCoexistenceClock */
    0x6652b8cau, /* sceKernelSetAlarm */
    0x7e65b999u, /* sceKernelCancelAlarm */
    0x034a921fu, /* sceKernelGetVTimerTime */
    0x20fff560u, /* sceKernelCreateVTimer */
    0xc68d9437u, /* sceKernelStartVTimer */
    0xd0aeee87u, /* sceKernelStopVTimer */
    0x328f9e52u, /* sceKernelDeleteVTimer */
    0xb3a59970u, /* sceKernelGetVTimerBase */
    0x5f32beaau, /* sceKernelReferVTimerStatus */
    0xc0b3ffd2u, /* sceKernelGetVTimerTimeWide */
    0x542ad630u, /* sceKernelSetVTimerTime */
    0xfb6425c3u, /* sceKernelSetVTimerTimeWide */
    0xd8b299aeu, /* sceKernelSetVTimerHandler */
    0x53b00e9au, /* sceKernelSetVTimerHandlerWide */
    0xd2d615efu, /* sceKernelCancelVTimerHandler */
    0x092968f4u, /* sceKernelCpuSuspendIntr */
    0x5f10d406u, /* sceKernelCpuResumeIntr */
    0x3b84732du, /* sceKernelCpuResumeIntrWithSync */
    0x47a0b729u, /* sceKernelIsCpuIntrSuspended */
    0xb55249d2u, /* sceKernelIsCpuIntrEnable */
    0xca04a2b9u, /* sceKernelRegisterSubIntrHandler */
    0xfb8e22ecu, /* sceKernelEnableSubIntr */
    0xd61e6961u, /* sceKernelReleaseSubIntrHandler */
    0x8a389411u, /* sceKernelDisableSubIntr */
    0x920f104au, /* sceKernelIcacheInvalidateAll */
    0xd8779ac6u, /* sceKernelIcacheClearAll */
    0xc2df770eu, /* sceKernelIcacheInvalidateRange */
    0x79d1c3fau, /* sceKernelDcacheWritebackAll */
    0xb435dec5u, /* sceKernelDcacheWritebackInvalidateAll */
    0x3ee30821u, /* sceKernelDcacheWritebackRange */
    0xbfa98062u, /* sceKernelDcacheInvalidateRange */
    0x34b9fa9eu, /* sceKernelDcacheWritebackInvalidateRange */
    0x617f3fe6u, /* sceDmacMemcpy */
    0xd97f94d8u, /* sceDmacTryMemcpy */
    0xc629af26u, /* sceUtilityLoadAvModule */
    0xf7d8d092u, /* sceUtilityUnloadAvModule */
    0x2a2b3de0u, /* sceUtilityLoadModule */
    0xe49bfe92u, /* sceUtilityUnloadModule */
    0x1579a159u, /* sceUtilityLoadNetModule */
    0x64d50c56u, /* sceUtilityUnloadNetModule */
    0x0d5bc6d2u, /* sceUtilityLoadUsbModule */
    0xf64910f0u, /* sceUtilityUnloadUsbModule */
    0xa5da2406u, /* sceUtilityGetSystemParamInt */
    0x34b78343u, /* sceUtilityGetSystemParamString */
    0x977de386u, /* sceKernelLoadModule */
    0xb7f46618u, /* sceKernelLoadModuleByID */
    0x50f0c1ecu, /* sceKernelStartModule */
    0xf0a26395u, /* sceKernelGetModuleId */
    0x644395e2u, /* sceKernelGetModuleIdList */
    0xd8b73127u, /* sceKernelGetModuleIdByAddress */
    0x748cbed9u, /* sceKernelQueryModuleInfo */
    0xd1ff982au, /* sceKernelStopModule */
    0x2e0911aau, /* sceKernelUnloadModule */
    0x67f17ed7u, /* sceFontNewLib */
    0xa834319du, /* sceFontOpen */
    0x574b6fbcu, /* sceFontDoneLib */
    0x0da7535eu, /* sceFontGetFontInfo */
    0xdcc80c2fu, /* sceFontGetCharInfo */
    0x980f4895u, /* sceFontGetCharGlyphImage */
    0x099ef33cu, /* sceFontFindOptimumFont */
    0x48293280u, /* sceFontSetResolution */
    0x3aea8cb6u, /* sceFontClose */
    0xbb8e7fe6u, /* sceFontOpenUserMemory */
    0x57fcb733u, /* sceFontOpenUserFile */
    0x27f6e642u, /* sceFontGetNumFontList */
    0xbc75d85bu, /* sceFontGetFontList */
    0xee232411u, /* sceFontSetAltCharacterCode */
    0x74b21701u, /* sceFontPixelToPointH */
    0xf8f0752eu, /* sceFontPixelToPointV */
    0x472694cdu, /* sceFontPointToPixelH */
    0x3c4b7e82u, /* sceFontPointToPixelV */
    0xf3f76017u, /* sceUtilityOskGetStatus */
    0x9790b33cu, /* sceUtilitySavedataShutdownStart */
    0x8874dbe0u, /* sceUtilitySavedataGetStatus */
    0xd4b95ffbu, /* sceUtilitySavedataUpdate */
    0x2ad8e239u, /* sceUtilityMsgDialogInitStart */
    0x95fc253bu, /* sceUtilityMsgDialogUpdate */
    0x9a1c91d7u, /* sceUtilityMsgDialogGetStatus */
    0x67af3428u, /* sceUtilityMsgDialogShutdownStart */
    0x4928bd96u, /* sceUtilityMsgDialogAbort */
    0x4db1e739u, /* sceUtilityNetconfInitStart */
    0x91e70e35u, /* sceUtilityNetconfUpdate */
    0x6332aa39u, /* sceUtilityNetconfGetStatus */
    0xf88155f6u, /* sceUtilityNetconfShutdownStart */
    0x24ac31ebu, /* sceUtilityGamedataInstallInitStart */
    0x4aecd179u, /* sceUtilityGamedataInstallUpdate */
    0xb57e95d9u, /* sceUtilityGamedataInstallGetStatus */
    0x32e32dcbu, /* sceUtilityGamedataInstallShutdownStart */
    0x180f7b62u, /* sceUtilityGamedataInstallAbort */
    0xbda7d894u, /* sceUtilityHtmlViewerGetStatus */
    0xd81957b7u, /* sceUtilityScreenshotGetStatus */
    0xc492f751u, /* sceUtilityGameSharingInitStart */
    0x7853182du, /* sceUtilityGameSharingUpdate */
    0x946963f3u, /* sceUtilityGameSharingGetStatus */
    0xefc6f80fu, /* sceUtilityGameSharingShutdownStart */
    0x50c4cd57u, /* sceUtilitySavedataInitStart */
    0x92e41280u, /* sceRegOpenRegistry */
    0xfa8a5739u, /* sceRegCloseRegistry */
    0x1d8a762eu, /* sceRegOpenCategory */
    0x0cae832bu, /* sceRegCloseCategory */
    0xd4475aa8u, /* sceRegGetKeyInfo */
    0xc5768d02u, /* sceRegGetKeyInfoByName */
    0x28a8e98au, /* sceRegGetKeyValue */
    0x30be0259u, /* sceRegGetKeyValueByName */
    0x2c0db9ddu, /* sceRegGetKeysNum */
    0x2d211135u, /* sceRegGetKeys */
    0xc69bebceu, /* sceOpenPSIDGetOpenPSID */
    0x36aa6e91u, /* sceImposeSetLanguageMode */
    0x24fd7bcfu, /* sceImposeGetLanguageMode */
    0xa089eca4u, /* sceKernelMemset */
    0x1839852au, /* sceKernelMemcpy */
    0x37fb5c42u, /* sceKernelGetGPI */
    0xa4fc06a4u, /* sceGeSetCallback */
    0x05db22ceu, /* sceGeUnsetCallback */
    0x3ad58b8cu, /* sceKernelSuspendDispatchThread */
    0x27e22ec2u, /* sceKernelResumeDispatchThread */
    0x912354a7u, /* sceKernelRotateThreadReadyQueue */
};

/* The imports called outside the list, in the order of their first call: any of them refuses a state, and a
 * refusal names them all. */
static struct { uint32_t nid, vcount; } s_other[96];
static uint32_t s_other_count;

static void note_import(uint32_t nid) {
    for (size_t i = 0; i < sizeof k_held_imports / sizeof k_held_imports[0]; i++)
        if (k_held_imports[i] == nid) return;
    if (s_other_count == sizeof s_other / sizeof s_other[0]) return;
    for (uint32_t i = 0; i < s_other_count; i++)
        if (s_other[i].nid == nid) return;
    s_other[s_other_count].nid = nid;
    s_other[s_other_count++].vcount = sr_display_vcount();
}

/* The blocks an import can be continued from, each with what is left of it as data: the scheduler's
 * own answer (sched_finish_parked_wait), or the handler's code from after its block on
 * (hle_*_restored). sched_preempt_answer is not here: any held import may end in it, and its answer
 * is with the thread. */
static const struct {
    uint32_t nid;
    SrParkWait wait;
} k_import_waits[] = {
    {0x984c27e7u, SR_PARK_VBLANK},   /* sceDisplayWaitVblankStart */
    {0x36cdfadeu, SR_PARK_VBLANK},   /* sceDisplayWaitVblank */
    {0xceadeb47u, SR_PARK_DELAY},    /* sceKernelDelayThread */
    {0xbd123d9eu, SR_PARK_DELAY},    /* sceKernelDelaySysClockThread */
    {0x68da9e36u, SR_PARK_DELAY_CB}, /* sceKernelDelayThreadCB */
    {0x1181e963u, SR_PARK_DELAY_CB}, /* sceKernelDelaySysClockThreadCB */
    {0x9ace131eu, SR_PARK_SLEEP},    /* sceKernelSleepThread */
    {0x82826f70u, SR_PARK_SLEEP_CB}, /* sceKernelSleepThreadCB */
    {0x4e3a1105u, SR_PARK_SEMA},     /* sceKernelWaitSema */
    {0x6d212bacu, SR_PARK_SEMA},     /* sceKernelWaitSemaCB */
    {0x278c0df5u, SR_PARK_JOIN},     /* sceKernelWaitThreadEnd */
    {0x840e8133u, SR_PARK_JOIN},     /* sceKernelWaitThreadEndCB */
    {0x402fcf22u, SR_PARK_EVF},      /* sceKernelWaitEventFlag */
    {0x328c546au, SR_PARK_EVF},      /* sceKernelWaitEventFlagCB */
    {0x876dbfadu, SR_PARK_PIPE},     /* sceKernelSendMsgPipe */
    {0x7c41f2c2u, SR_PARK_PIPE},     /* sceKernelSendMsgPipeCB */
    {0x74829b76u, SR_PARK_PIPE},     /* sceKernelReceiveMsgPipe */
    {0xfbfa697du, SR_PARK_PIPE},     /* sceKernelReceiveMsgPipeCB */
    {0x136caf51u, SR_PARK_SOUND},    /* sceAudioOutputBlocking */
    {0x13f592bcu, SR_PARK_SOUND},    /* sceAudioOutputPannedBlocking */
    {0xe0727056u, SR_PARK_SOUND},    /* sceAudioSRCOutputBlocking */
    {0x8986295eu, SR_PARK_SOUND},    /* sceVaudioOutputBlocking */
    {0x2d53f36eu, SR_PARK_SOUND},    /* sceAudioOutput2OutputBlocking */
    {0xd979e9bfu, SR_PARK_FPL}, /* sceKernelAllocateFpl */
    {0xe7282cb6u, SR_PARK_FPL}, /* sceKernelAllocateFplCB */
    {0xbed27435u, SR_PARK_VPL}, /* sceKernelAllocateVpl */
    {0xec0a693fu, SR_PARK_VPL}, /* sceKernelAllocateVplCB */
    {0xbed27435u, SR_PARK_VPL_GRANTED}, /* sceKernelAllocateVpl */
    {0xec0a693fu, SR_PARK_VPL_GRANTED}, /* sceKernelAllocateVplCB */
    {0xfa835cdeu, SR_PARK_TLSPL}, /* sceKernelGetTlsAddr */
    {0x3e0271d3u, SR_PARK_VOLATILE}, /* sceKernelVolatileMemLock */
    {0x23c31ffeu, SR_PARK_VOLATILE}, /* scePowerVolatileMemLock */
    {0x6a638d83u, SR_PARK_IO_READ}, /* sceIoRead */
    {0x8ef08fceu, SR_PARK_UMD}, /* sceUmdWaitDriveStat */
    {0x56202973u, SR_PARK_UMD}, /* sceUmdWaitDriveStatWithTimer */
    {0x4a9e5e29u, SR_PARK_UMD_CB}, /* sceUmdWaitDriveStatCB */
    {0xc6183d47u, SR_PARK_UMD_ACTIVATE}, /* sceUmdActivate */
    {0x6a8c3cd5u, SR_PARK_ATRAC}, /* sceAtracDecodeData */
    {0x18260574u, SR_PARK_MBX}, /* sceKernelReceiveMbx */
    {0xf3986382u, SR_PARK_MBX}, /* sceKernelReceiveMbxCB */
    {0xb011b11fu, SR_PARK_MUTEX}, /* sceKernelLockMutex */
    {0x5bf4dd27u, SR_PARK_MUTEX}, /* sceKernelLockMutexCB */
    {0xbea46419u, SR_PARK_LWMUTEX}, /* sceKernelLockLwMutex */
    {0x1fc64e09u, SR_PARK_LWMUTEX}, /* sceKernelLockLwMutexCB */
    {0x7cff8cf3u, SR_PARK_LWMUTEX}, /* _sceKernelLockLwMutex */
    {0x31327f19u, SR_PARK_LWMUTEX}, /* _sceKernelLockLwMutexCB */
};

static int import_continues(uint32_t nid, SrParkWait wait) {
    if (wait == SR_PARK_ANSWER) {
        for (size_t i = 0; i < sizeof k_held_imports / sizeof k_held_imports[0]; i++)
            if (k_held_imports[i] == nid) return 1;
        return 0;
    }
    for (size_t i = 0; i < sizeof k_import_waits / sizeof k_import_waits[0]; i++)
        if (k_import_waits[i].nid == nid && k_import_waits[i].wait == wait) return 1;
    return 0;
}

static void finish_import(CpuState *s, uint32_t nid) {
    uint32_t result;
    switch (sched_parked_wait()) {
    case SR_PARK_SEMA:
        result = hle_sema_wait_restored(s, nid == 0x6d212bacu);
        break;
    case SR_PARK_JOIN:
        result = hle_thread_end_wait_restored(s, nid == 0x840e8133u);
        break;
    case SR_PARK_EVF:
        result = hle_event_flag_wait_restored(s, nid == 0x328c546au);
        break;
    case SR_PARK_PIPE:
        result = hle_msg_pipe_restored(s, nid == 0x876dbfadu || nid == 0x7c41f2c2u,
                                       nid == 0x7c41f2c2u || nid == 0xfbfa697du);
        break;
    case SR_PARK_SOUND:
        result = hle_sound_wait_restored();
        break;
    case SR_PARK_FPL:
        result = hle_fpl_wait_restored(s, nid == 0xe7282cb6u);
        break;
    case SR_PARK_VPL:
    case SR_PARK_VPL_GRANTED:
        result = hle_vpl_wait_restored(s, nid == 0xec0a693fu);
        break;
    case SR_PARK_MBX:
        result = hle_mbx_wait_restored(s, nid == 0xf3986382u);
        break;
    case SR_PARK_MUTEX:
        result = hle_mutex_wait_restored(s, nid == 0x5bf4dd27u);
        break;
    case SR_PARK_LWMUTEX:
        result = hle_lwmutex_wait_restored(s, nid == 0x1fc64e09u || nid == 0x31327f19u);
        break;
    case SR_PARK_ATRAC:
        result = hle_atrac_decode_restored();
        break;
    case SR_PARK_IO_READ:
        result = hle_io_read_restored();
        break;
    case SR_PARK_UMD:
        result = hle_umd_wait_restored(s, nid == 0x56202973u);
        break;
    case SR_PARK_UMD_CB:
        result = hle_umd_wait_cb_restored(s);
        break;
    case SR_PARK_UMD_ACTIVATE:
        result = hle_umd_activate_restored();
        break;
    case SR_PARK_TLSPL:
        result = hle_tlspl_wait_restored(s);
        break;
    case SR_PARK_VOLATILE:
        result = hle_volatile_wait_restored();
        break;
    case SR_PARK_DELAY_CB:
        result = hle_delay_cb_restored();
        break;
    default:
        result = sched_finish_parked_wait();
        break;
    }
    sr_hle_import_finish_restored(s, nid, result);
}

/* ---- a thread's host frames, as data --------------------------------------------------------- */

static SrResumeStatus describe_thread(uint32_t uid, SrResumeFrame *frames, uint32_t capacity, uint32_t *count,
                                      char *detail, size_t detail_cap) {
    SrStateThreadPark park;
    const char *why = "";
    const SrResumeStatus status = sched_state_park(uid, &park, &why);
    *count = 0u;
    if (status != SR_RESUME_OK) {
        snprintf(detail, detail_cap, "%s", why);
        return status;
    }
    if (park.pending) {
        memcpy(frames, park.pending, park.pending_count * sizeof *frames);   /* one a state held: it fits */
        *count = park.pending_count;
        return SR_RESUME_OK;
    }
    if (!park.in_import) return sr_resume_describe(park.stack, s_cpu, frames, capacity, count, detail, detail_cap);
    if (!import_continues(park.nid, park.wait)) {
        const char *name = hle_import_name(park.nid);
        snprintf(detail, detail_cap, "inside %s (0x%08" PRIx32 "), which cannot be continued from data",
                 name ? name : "an import", park.nid);
        return SR_RESUME_NOT_PARKED;
    }
    return sr_resume_describe_import(park.stack, s_cpu, park.nid, frames, capacity, count, detail, detail_cap);
}

/* Check a loaded thread's frames against this build and against the thread itself: an import point
 * names the import the thread waits in. Then give them to the scheduler. */
static SrResumeStatus adopt_thread(const SrStateThreadRef *thread, const SrResumeFrame *frames, uint32_t count,
                                   char *detail, size_t detail_cap) {
    const SrResumeStatus status = sr_resume_validate(s_cpu, frames, count, detail, detail_cap);
    if (status != SR_RESUME_OK) return status;
    const SrResumeFrame *innermost = &frames[count - 1u];
    const int in_import = innermost->kind == SR_RESUME_POINT_IMPORT;
    if (in_import != thread->in_import ||
        (in_import && (innermost->pc != thread->nid || !import_continues(thread->nid, thread->wait)))) {
        snprintf(detail, detail_cap, "it waits in import 0x%08" PRIx32 ", its frames end at 0x%08" PRIx32,
                 thread->nid, innermost->pc);
        return SR_RESUME_NO_RESUME_POINT;
    }
    if (sched_state_attach(thread->uid, frames, count)) return SR_RESUME_OK;
    snprintf(detail, detail_cap, "no host stack for it, or it has ended");
    return SR_RESUME_BUSY;
}

static void resume_thread(CpuState *s, uint32_t uid, const SrResumeFrame *frames, uint32_t count) {
    char detail[160] = "";
    const SrResumeStatus status = dispatch_resume_from_host(s, frames, count, detail, sizeof detail);
    if (status == SR_RESUME_OK) return;
    /* adopt_thread checked these frames; a refusal now is a defect of the runtime. */
    fprintf(stderr, "SEMANTIC_BOUNDARY: RESUME_FAULT: thread 0x%" PRIx32 " cannot resume: %s (%s)\n", uid,
            sr_resume_status_name(status), detail);
    dispatch_record_resume_fault();
    fflush(stderr);
    exit(1);
}

/* ---- the segments ----------------------------------------------------------------------------- */

typedef struct {
    void (*walk)(SrStateIo *io);
} Walk;

static NkStateStatus walk_save(void *ctx, NkStateBuf *out, char *detail, size_t detail_cap) {
    SrStateIo io = {0};
    ((const Walk *)ctx)->walk(&io);
    if (!io.failed && !nkstate_buf_put(out, io.out, io.out_len)) {
        io.no_memory = 1;
        sr_state_fail(&io, "out of memory for %zu bytes", io.out_len);
    }
    free(io.out);
    if (!io.failed) return NKSTATE_OK;
    snprintf(detail, detail_cap, "%s", io.why);
    return io.no_memory ? NKSTATE_NO_MEMORY : NKSTATE_NOT_HELD;
}

static NkStateStatus walk_load(void *ctx, const uint8_t *payload, size_t len, char *detail, size_t detail_cap) {
    SrStateIo io = {0};
    io.loading = 1;
    io.in = payload;
    io.in_len = len;
    ((const Walk *)ctx)->walk(&io);
    if (!io.failed && io.in_pos != len) sr_state_fail(&io, "%zu bytes are left over", len - io.in_pos);
    if (!io.failed) return NKSTATE_OK;
    snprintf(detail, detail_cap, "%s", io.why);
    return NKSTATE_SEGMENT_PAYLOAD;
}

/* The settings that decide what a held import does or draws, beside the clock's own, which the
 * scheduler's walk holds: a state goes on under the ones it was made with. Host input is not one:
 * the pad after a load is whatever the loaded run's keys, pad or SR_PAD pulse give. */
static const struct {
    const char *name;
    int only_one;   /* on only when exactly "1"; otherwise on whenever it is set */
} k_settings[] = {
    {"SR_GE_TIMING", 1},      /* when lists complete */
    {"SR_WAIT_TIMING", 1},    /* when a delay and a semaphore's timeout end */
    {"SR_NO2DZ", 0},          /* the software GE's bisecting switches: what it draws into VRAM */
    {"SR_NOATEST", 0},
    {"SR_NOBILINEAR", 0},
    {"SR_NOCULL", 0},
    {"SR_NOFOG", 0},
    {"SR_NOLIGHT", 0},
};

static void settings_walk(SrStateIo *io) {
    for (size_t i = 0; i < sizeof k_settings / sizeof k_settings[0]; i++) {
        const char *value = getenv(k_settings[i].name);
        const uint8_t here = value != NULL && (!k_settings[i].only_one || strcmp(value, "1") == 0);
        uint8_t held = here;
        SR_STATE_FIELD(io, held);
        if (!io->failed && held != here)
            sr_state_fail(io, "%s is %s, the state's is %s", k_settings[i].name, here ? "on" : "off",
                          held ? "on" : "off");
    }
}

/* The registers: the live file, which an interrupt taken while no thread runs starts from, as
 * uid 0, then each thread's. The scheduler's segment is loaded first, so the threads exist. */
static uint32_t cpu_list(NkStateThread *list) {
    static SrStateThreadRef refs[SR_STATE_MAX_THREADS];
    const uint32_t n = sched_state_threads(refs);
    list[0].uid = 0u;
    list[0].cpu = s_cpu;
    for (uint32_t i = 0; i < n; i++) {
        list[i + 1u].uid = refs[i].uid;
        list[i + 1u].cpu = refs[i].cpu;
    }
    return n + 1u;
}

static NkStateStatus cpu_save(void *ctx, NkStateBuf *out, char *detail, size_t detail_cap) {
    (void)ctx;
    NkStateThread list[SR_STATE_MAX_THREADS + 1u];
    const uint32_t n = cpu_list(list);
    return nkstate_cpu_save(list, n, out, detail, detail_cap);
}

static NkStateStatus cpu_load(void *ctx, const uint8_t *payload, size_t len, char *detail, size_t detail_cap) {
    (void)ctx;
    NkStateThread list[SR_STATE_MAX_THREADS + 1u];
    const uint32_t n = cpu_list(list);
    return nkstate_cpu_load(list, n, payload, len, detail, detail_cap);
}

static uint8_t *guest_arena(void) { return g_mem - SR_RAM_BASE; }

static NkStateStatus pages_save(void *ctx, NkStateBuf *out, char *detail, size_t detail_cap) {
    (void)ctx;
    return nkstate_pages_save(guest_arena(), SR_GUEST_ARENA_SIZE, out, detail, detail_cap);
}

static NkStateStatus pages_load(void *ctx, const uint8_t *payload, size_t len, char *detail, size_t detail_cap) {
    (void)ctx;
    return nkstate_pages_load(guest_arena(), SR_GUEST_ARENA_SIZE, payload, len, detail, detail_cap);
}

/* The frames of every thread, a thread with no host frames as an empty list. */
typedef struct {
    NkStateThreadFrames threads[SR_STATE_MAX_THREADS];
    SrStateThreadRef refs[SR_STATE_MAX_THREADS];
    SrResumeFrame *storage;
    uint32_t count;
} FrameSet;

static int frame_set_open(FrameSet *set) {
    memset(set, 0, sizeof *set);
    set->count = sched_state_threads(set->refs);
    set->storage = (SrResumeFrame *)calloc((size_t)set->count + 1u, SR_RESUME_MAX_FRAMES * sizeof *set->storage);
    if (!set->storage) return 0;
    for (uint32_t i = 0; i < set->count; i++) {
        set->threads[i].uid = set->refs[i].uid;
        set->threads[i].capacity = SR_RESUME_MAX_FRAMES;
        set->threads[i].frames = set->storage + (size_t)i * SR_RESUME_MAX_FRAMES;
    }
    return 1;
}

static NkStateStatus frame_set_describe(FrameSet *set, char *detail, size_t detail_cap) {
    for (uint32_t i = 0; i < set->count; i++) {
        char why[160] = "";
        if (!set->refs[i].has_frames) continue;
        const SrResumeStatus status = describe_thread(set->refs[i].uid, set->threads[i].frames,
                                                      set->threads[i].capacity, &set->threads[i].count, why,
                                                      sizeof why);
        if (status == SR_RESUME_OK) continue;
        snprintf(detail, detail_cap, "thread 0x%" PRIx32 ": %s (%s)", set->refs[i].uid,
                 sr_resume_status_name(status), why);
        return NKSTATE_NOT_QUIET;
    }
    return NKSTATE_OK;
}

static FrameSet s_frames; /* large; a state is saved or loaded one at a time */

/* Whether every thread can be described now. A request that waits asks this at each pass of the scheduler,
 * so nothing is allocated, and the thread that stood in the way last time is asked first. */
static int threads_quiet(char *detail, size_t detail_cap) {
    static SrStateThreadRef refs[SR_STATE_MAX_THREADS];
    static SrResumeFrame frames[SR_RESUME_MAX_FRAMES];
    static uint32_t s_blocker;
    const uint32_t n = sched_state_threads(refs);
    uint32_t first = 0u;
    while (first < n && refs[first].uid != s_blocker) first++;
    for (uint32_t k = 0; k <= n; k++) {
        const uint32_t i = k ? k - 1u : first;
        char why[160] = "";
        uint32_t count;
        if (i >= n || !refs[i].has_frames || (k && i == first)) continue;
        const SrResumeStatus status = describe_thread(refs[i].uid, frames, SR_RESUME_MAX_FRAMES, &count, why, sizeof why);
        if (status == SR_RESUME_OK) continue;
        s_blocker = refs[i].uid;
        snprintf(detail, detail_cap, "thread 0x%" PRIx32 ": %s (%s)", refs[i].uid, sr_resume_status_name(status), why);
        return 0;
    }
    return 1;
}

static NkStateStatus frames_save(void *ctx, NkStateBuf *out, char *detail, size_t detail_cap) {
    (void)ctx;
    if (!frame_set_open(&s_frames)) return NKSTATE_NO_MEMORY;
    NkStateStatus status = frame_set_describe(&s_frames, detail, detail_cap);
    if (status == NKSTATE_OK) status = nkstate_frames_save(s_frames.threads, s_frames.count, out, detail, detail_cap);
    free(s_frames.storage);
    return status;
}

static NkStateStatus frames_load(void *ctx, const uint8_t *payload, size_t len, char *detail, size_t detail_cap) {
    (void)ctx;
    if (!frame_set_open(&s_frames)) return NKSTATE_NO_MEMORY;
    NkStateStatus status = nkstate_frames_load(s_frames.threads, s_frames.count, payload, len, detail, detail_cap);
    for (uint32_t i = 0; status == NKSTATE_OK && i < s_frames.count; i++) {
        const uint32_t uid = s_frames.refs[i].uid, count = s_frames.threads[i].count;
        char why[160] = "";
        if (!s_frames.refs[i].has_frames && count == 0u) continue;
        const SrResumeStatus adopted = adopt_thread(&s_frames.refs[i], s_frames.threads[i].frames, count, why,
                                                    sizeof why);
        if (adopted == SR_RESUME_OK) continue;
        snprintf(detail, detail_cap, "thread 0x%" PRIx32 ": %s (%s)", uid, sr_resume_status_name(adopted), why);
        status = NKSTATE_SEGMENT_PAYLOAD;
    }
    free(s_frames.storage);
    return status;
}

static Walk s_settings_walk = {settings_walk};
static Walk s_sched_walk = {sched_state_walk};
static Walk s_kernel_walk = {hle_kernel_state_walk};
static Walk s_sync_walk = {hle_sync_state_walk};
static Walk s_callback_walk = {hle_callback_state_walk};
static Walk s_sound_walk = {hle_sound_state_walk};
static Walk s_pool_walk = {hle_pool_state_walk};
static Walk s_module_walk = {hle_module_state_walk};
static Walk s_font_walk = {hle_font_state_walk};
static Walk s_dialog_walk = {hle_dialog_state_walk};
static Walk s_registry_walk = {hle_registry_state_walk};
static Walk s_utility_walk = {hle_utility_module_state_walk};
static Walk s_vtimer_walk = {hle_vtimer_state_walk};
static Walk s_interrupt_walk = {hle_interrupt_state_walk};
static Walk s_rtc_walk = {hle_rtc_state_walk};
static Walk s_power_walk = {hle_power_state_walk};
static Walk s_atrac_walk = {hle_atrac_state_walk};
static Walk s_file_walk = {hle_io_state_walk};
static Walk s_umd_walk = {hle_umd_state_walk};
static Walk s_ctrl_walk = {hle_ctrl_state_walk};
static Walk s_display_walk = {hle_display_state_walk};
static Walk s_ge_walk = {ge_state_walk};
static Walk s_ge_list_walk = {hle_ge_state_walk};

/* In load order: the settings first, then the registers and frames need the threads, the frames need guest memory. */
static const NkStateExporter k_exporters[] = {
    {"SETT", "settings", 1u, walk_save, walk_load, &s_settings_walk},
    {"SCHD", "scheduler", 1u, walk_save, walk_load, &s_sched_walk},
    {"CPU ", "registers", 1u, cpu_save, cpu_load, NULL},
    {NKSTATE_PAGES_TAG, "guest memory", NKSTATE_PAGES_VERSION, pages_save, pages_load, NULL},
    {"KERN", "kernel object ids and the user partition", 1u, walk_save, walk_load, &s_kernel_walk},
    {"MODL", "loaded modules", 2u, walk_save, walk_load, &s_module_walk},
    {"SYNC", "semaphores, event flags, message pipes, mutexes and mailboxes", 1u, walk_save, walk_load, &s_sync_walk},
    {"POOL", "memory pools", 2u, walk_save, walk_load, &s_pool_walk},
    {"CALB", "callbacks", 2u, walk_save, walk_load, &s_callback_walk},
    {"FILE", "files", 2u, walk_save, walk_load, &s_file_walk},
    {"UMD ", "disc drive", 1u, walk_save, walk_load, &s_umd_walk},
    {"FONT", "fonts", 1u, walk_save, walk_load, &s_font_walk},
    {"DLOG", "dialogs", 2u, walk_save, walk_load, &s_dialog_walk},
    {"SREG", "system registry", 1u, walk_save, walk_load, &s_registry_walk},
    {"UTIL", "system modules", 1u, walk_save, walk_load, &s_utility_walk},
    {"VTIM", "VTimers", 2u, walk_save, walk_load, &s_vtimer_walk},
    {"INTR", "VBLANK handlers", 1u, walk_save, walk_load, &s_interrupt_walk},
    {"RTC ", "calendar", 1u, walk_save, walk_load, &s_rtc_walk},
    {"POWR", "power and clocks", 1u, walk_save, walk_load, &s_power_walk},
    {"ATRC", "ATRAC tracks and decoders", 2u, walk_save, walk_load, &s_atrac_walk},
    {"SOND", "sound channels and the mixer", 2u, walk_save, walk_load, &s_sound_walk},
    {"CTRL", "pad", 1u, walk_save, walk_load, &s_ctrl_walk},
    {"DISP", "display", 1u, walk_save, walk_load, &s_display_walk},
    {"GE  ", "GE registers and depth", 1u, walk_save, walk_load, &s_ge_walk},
    {"GELQ", "GE list queue", 1u, walk_save, walk_load, &s_ge_list_walk},
    {NKSTATE_FRAMES_TAG, "resume frames", NKSTATE_FRAMES_VERSION, frames_save, frames_load, NULL},
};
#define EXPORTER_COUNT (sizeof k_exporters / sizeof k_exporters[0])

/* ---- saving ------------------------------------------------------------------------------------ */

static int s_pending;              /* a state was asked for and not taken yet */
static unsigned long s_skip;       /* SR_DIRECT_STATE_SKIP: the points still to pass over */
static uint32_t s_inside;          /* SR_DIRECT_STATE_INSIDE: only points with a thread in this import count */
static uint32_t s_asked_vcount;
static int s_ran;                  /* the scheduler has made a pass: the guest was started */

static void save_refused(const char *reason, const char *detail) {
    s_pending = 0;
    fprintf(stderr, "DIRECTSTATE_REFUSED reason=%s frame=%" PRIu32 " detail=%s\n", reason, sr_display_vcount(),
            detail[0] ? detail : "-");
    for (uint32_t i = 0; i < s_other_count; i++) {
        const char *name = hle_import_name(s_other[i].nid);
        fprintf(stderr, "DIRECTSTATE_NOT_HELD import=%s nid=0x%08" PRIx32 " first_frame=%" PRIu32 "\n",
                name ? name : "?", s_other[i].nid, s_other[i].vcount);
    }
    if (s_other_count == sizeof s_other / sizeof s_other[0])
        fprintf(stderr, "DIRECTSTATE_NOT_HELD more=unknown: the list is full\n");
    fflush(stderr);
}

/* A run changed by an enhancement keeps state of its own (ace.h), which no segment holds. */
static int authentic(char *detail, size_t cap) {
    const char *what = g_ace_on ? "Ace Mode" : g_timing_package_on ? "a timing package" : NULL;
    if (!what) return 1;
    snprintf(detail, cap, "%s is on, and its state has no exporter", what);
    return 0;
}

/* 1 when the program and the runtime hold nothing a state would miss, whatever the moment. */
static int save_possible(char *detail, size_t cap) {
    if (!authentic(detail, cap)) return 0;
    if (s_other_count) {
        const char *name = hle_import_name(s_other[0].nid);
        snprintf(detail, cap, "%s (0x%08" PRIx32 "), called at frame %" PRIu32 ": the state behind it has no exporter",
                 name ? name : "an import", s_other[0].nid, s_other[0].vcount);
        return 0;
    }
    return hle_registry_state_possible(detail, cap) && hle_ctrl_state_quiet(detail, cap) && ge_state_quiet(detail, cap) &&
           hle_sound_state_possible(detail, cap) && hle_module_state_possible(detail, cap);
}

/* For a test: 0 to pass this point over (SR_DIRECT_STATE_INSIDE, SR_DIRECT_STATE_SKIP). */
static int point_wanted(void) {
    if (s_inside) {
        static SrStateThreadRef refs[SR_STATE_MAX_THREADS];
        const uint32_t n = sched_state_threads(refs);
        uint32_t i = 0;
        while (i < n && !(refs[i].has_frames && refs[i].in_import && refs[i].nid == s_inside)) i++;
        if (i == n) return 0;
    }
    if (!s_skip) return 1;
    s_skip--;
    return 0;
}

/* What stood in the way at the last point that was passed over. */
static char s_not_quiet[320];
static uint32_t s_wait_line_vcount;   /* when the next line about the wait is due */
static uint32_t s_held_tries, s_held_next_vcount;

static void still_waiting(void) {
    fprintf(stderr, "DIRECTSTATE_WAITING frame=%" PRIu32 " asked=%" PRIu32 " detail=%s\n", sr_display_vcount(),
            s_asked_vcount, s_not_quiet[0] ? s_not_quiet : "-");
    fflush(stderr);
}

/* Whether a state is asked for now, or was and still waits. */
static int state_asked(void) {
    const uint32_t vcount = sr_display_vcount();
    static uint32_t last = UINT32_MAX;
    if (vcount != last) {
        last = vcount;
        (void)iso_digest(ISO_STEP, NULL);
    }
    if (!sr_direct_state_asked(vcount)) return s_pending;
    if (s_pending) {
        still_waiting();   /* asked again: the first request stands */
        return 1;
    }
    s_pending = 1;
    s_asked_vcount = vcount;
    s_wait_line_vcount = vcount + DIRECT_STATE_FIRST_WAIT_LINE;
    s_not_quiet[0] = '\0';
    s_held_tries = 0u;
    return 1;
}

/* sr_yield's question: not while a try that failed has to wait before the next. */
static int state_due(void) {
    return state_asked() && !(s_held_tries && (int32_t)(sr_display_vcount() - s_held_next_vcount) < 0);
}

static void save_at_point(void) {
    char detail[320] = "";
    static SrStateThreadRef left[SR_STATE_MAX_THREADS];
    if (sched_state_threads(left) == 0u) {
        save_refused("ended", "no guest thread is left");
        return;
    }
    NkStateRequirement required[EXPORTER_COUNT];
    NkStateBuf image = {0};
    int ready = iso_digest(ISO_CACHED, NULL);
    if (ready != 1) {
        save_refused("disc-image", ready ? "cannot read the disc image" : "disc image digest pending");
        return;
    }
    if (!save_possible(detail, sizeof detail)) {
        save_refused(nkstate_status_name(NKSTATE_MISSING_EXPORTER), detail);
        return;
    }
    NkStateStatus status = NKSTATE_OK;
    if (!sched_state_quiet(detail, sizeof detail) || !hle_ge_state_quiet(detail, sizeof detail) ||
        !hle_io_state_quiet(detail, sizeof detail) || !hle_dialog_state_quiet(detail, sizeof detail) ||
        !threads_quiet(detail, sizeof detail))
        status = NKSTATE_NOT_QUIET;
    if (status == NKSTATE_NOT_QUIET) {
        memcpy(s_not_quiet, detail, sizeof s_not_quiet);
        if ((int32_t)(sr_display_vcount() - s_wait_line_vcount) >= 0) {
            s_wait_line_vcount = sr_display_vcount() + DIRECT_STATE_NEXT_WAIT_LINE;
            still_waiting();
        }
        return;   /* the next pass may be the point */
    }
    if (status == NKSTATE_OK && s_held_tries && (int32_t)(sr_display_vcount() - s_held_next_vcount) < 0) return;
    if (status == NKSTATE_OK && !point_wanted()) return;
    if (status == NKSTATE_OK) {
        /* The depth surface the GE holds goes back to VRAM first, as before any CPU read. */
        if (g_sr_vram_read_pending)
            sr_ge_vram_read_prepare(sr_vram_cpu_address(SR_VRAM_CPU_BASE), 0x00200000u);
        for (size_t i = 0; i < EXPORTER_COUNT; i++) {
            memcpy(required[i].tag, k_exporters[i].tag, sizeof required[i].tag);
            required[i].name = k_exporters[i].name;
        }
        status = nkstate_capture(&s_config.self, required, EXPORTER_COUNT, k_exporters, EXPORTER_COUNT, &image,
                                 detail, sizeof detail);
    }
    if (status == NKSTATE_OK) status = nkstate_write_file(s_config.save_path, &image, detail, sizeof detail);
    if (status == NKSTATE_NOT_HELD && ++s_held_tries < DIRECT_STATE_HELD_TRIES) {
        s_held_next_vcount = sr_display_vcount() + (12u << (s_held_tries - 1u));
        memcpy(s_not_quiet, detail, sizeof s_not_quiet);
        still_waiting();
    } else if (status != NKSTATE_OK) {
        save_refused(nkstate_status_name(status), detail);
    } else {
        static SrStateThreadRef refs[SR_STATE_MAX_THREADS];
        s_pending = 0;
        fprintf(stderr, "DIRECTSTATE_SAVED frame=%" PRIu32 " asked=%" PRIu32 " bytes=%zu threads=%" PRIu32
                " path=%s\n", sr_display_vcount(), s_asked_vcount, image.len, sched_state_threads(refs),
                s_config.save_path);
        fflush(stderr);
        sr_direct_state_image();
    }
    nkstate_buf_free(&image);
}

static void state_point(void) {
    s_ran = 1;
    if (state_asked()) save_at_point();
}

/* The run ends with a request still waiting for its point, or before the VBLANK of one: say so,
 * never leave it silent. */
static void state_exit(void) {
    static int told;   /* by sr_run_end's note or as an exit handler */
    char detail[400];
    if (told) return;
    told = 1;
    if (s_pending) {
        snprintf(detail, sizeof detail, "the run ended before a state could be taken%s%s",
                 s_not_quiet[0] ? "; at the last point: " : "", s_not_quiet);
        save_refused(nkstate_status_name(NKSTATE_NOT_QUIET), detail);
    }
    const uint32_t unreached = sr_direct_state_unreached();
    if (!s_ran || unreached == 0u) return;
    snprintf(detail, sizeof detail, "the run ended before frame %" PRIu32 ", which SR_SAVESTATE_AT asks for", unreached);
    save_refused("not-reached", detail);
}

/* ---- loading ------------------------------------------------------------------------------------ */

static void load_refused(const char *reason, const char *detail) {
    fprintf(stderr, "DIRECTSTATE_LOAD_REFUSED reason=%s detail=%s\n", reason, detail[0] ? detail : "-");
    fflush(stderr);
    exit(1);
}

/* Once, before any guest thread exists, in a process that has done exactly what the saved one had
 * done by here: the segments hold everything that has changed since. */
static int state_restore(void) {
    static SrStateThreadRef refs[SR_STATE_MAX_THREADS];
    const char *path = s_config.load_path;
    char detail[320] = "";
    NkStateBuf file = {0};
    s_config.load_path = NULL;
    if (!path) return 0;
    if (!authentic(detail, sizeof detail) || !ge_state_quiet(detail, sizeof detail) ||
        !hle_ctrl_state_quiet(detail, sizeof detail))
        load_refused(nkstate_status_name(NKSTATE_MISSING_EXPORTER), detail);
    const NkStateExpect expect = {&s_config.self, 1, k_exporters, EXPORTER_COUNT};
    NkStateStatus status = nkstate_read_file(path, &file, detail, sizeof detail);
    if (status == NKSTATE_OK) status = nkstate_restore(file.data, file.len, &expect, detail, sizeof detail);
    if (status != NKSTATE_OK) load_refused(nkstate_status_name(status), detail);
    fprintf(stderr, "DIRECTSTATE_GE renderer=%s worker=%s\n",
            ge_get_gpu_hooks() ? "vulkan" : "software", hle_ge_worker_mode());
    fprintf(stderr, "DIRECTSTATE_LOADED frame=%" PRIu32 " bytes=%zu threads=%" PRIu32 "\n", sr_display_vcount(),
            file.len, sched_state_threads(refs));
    fflush(stderr);
    nkstate_buf_free(&file);
    sr_direct_state_image();
    hle_display_state_present();
    return 1;
}

/* ---- the switch --------------------------------------------------------------------------------- */

void sr_direct_state_install(int scheduled) {
    if (!sr_direct_state_config(&s_config)) return;
    const char *why = !scheduled
        ? "reason=no-scheduler frame=start detail=start the game with --sched or --gui"
        : sr_resume_body_count() == 0u
        ? "reason=no-resume-points frame=start detail=this program was not translated with codegen.py --state-resume"
        : sr_stale_enabled()
        ? "reason=missing-exporter frame=start detail=stale-code detection is on, and its record has no exporter"
        : NULL;
#ifdef NK_PORT_API
    if (!why)
        why = "reason=missing-exporter frame=start detail=this game has a port's own code, and its state has no exporter";
#endif
    if (why) {
        fprintf(stderr, "DIRECTSTATE_REFUSED %s\n", why);
        fflush(stderr);
        exit(1);
    }
    sr_hle_init();   /* before a load: the first import must find nothing left to set up */
    sr_resume_import = finish_import;
    sr_sched_resume_thread = resume_thread;
    static const SrWaitDetach policies[] = {hle_msg_pipe_detach, hle_vpl_detach, hle_volatile_detach, hle_mutex_detach,
                                            hle_tlspl_detach, NULL};
    sr_sched_state_detach = policies;
    if (s_config.save_path) {
        const char *skip = getenv("SR_DIRECT_STATE_SKIP");
        const char *inside = getenv("SR_DIRECT_STATE_INSIDE");
        s_skip = skip ? strtoul(skip, NULL, 10) : 0u;
        s_inside = inside ? (uint32_t)strtoul(inside, NULL, 16) : 0u;
        sr_import_note = note_import;
        sr_sched_state_point = state_point;
        sr_sched_state_due = state_due;
        sr_run_end_note = state_exit;
        (void)atexit(state_exit);
    }
    if (s_config.load_path) sr_sched_state_restore = state_restore;
}
