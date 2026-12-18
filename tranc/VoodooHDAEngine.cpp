#include "License.h"

#include "VoodooHDAEngine.h"
#include "VoodooHDADevice.h"
#include "Common.h"
#include "Verbs.h"
#include "OssCompat.h"
#include "Tables.h"
#include "LegionHarmanFIR.h"

#include <libkern/version.h>
#include <sys/sysctl.h>
#include <IOKit/audio/IOAudioDefines.h>
#include <IOKit/audio/IOAudioPort.h>
#include <IOKit/audio/IOAudioSelectorControl.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/pci/IOPCIDevice.h>

#ifdef TIGER
#include "TigerAdditionals.h"
#endif

#define super IOAudioEngine
OSDefineMetaClassAndStructors(VoodooHDAEngine, IOAudioEngine)

int gVoodooHarmanDspEnable = 1;
int gVoodooHarmanDspGain = 85;
static bool gHarmanSysctlRegistered = false;

static const float kSoftVolGain[101] = {
	0.0000000f, 0.0042073f, 0.0044463f, 0.0046989f, 0.0049659f, 0.0052481f, 0.0055463f, 0.0058614f, 0.0061944f, 0.0065464f,
	0.0069183f, 0.0073114f, 0.0077268f, 0.0081658f, 0.0086298f, 0.0091201f, 0.0096383f, 0.0101859f, 0.0107647f, 0.0113763f,
	0.0120226f, 0.0127057f, 0.0134276f, 0.0141906f, 0.0149968f, 0.0158489f, 0.0167494f, 0.0177011f, 0.0187068f, 0.0197697f,
	0.0208930f, 0.0220800f, 0.0233346f, 0.0246604f, 0.0260615f, 0.0275423f, 0.0291072f, 0.0307610f, 0.0325087f, 0.0343558f,
	0.0363078f, 0.0383707f, 0.0405509f, 0.0428549f, 0.0452898f, 0.0478630f, 0.0505825f, 0.0534564f, 0.0564937f, 0.0597035f,
	0.0630957f, 0.0666807f, 0.0704693f, 0.0744732f, 0.0787046f, 0.0831764f, 0.0879023f, 0.0928966f, 0.0981748f, 0.1037528f,
	0.1096478f, 0.1158777f, 0.1224616f, 0.1294196f, 0.1367729f, 0.1445440f, 0.1527566f, 0.1614359f, 0.1706082f, 0.1803018f,
	0.1905461f, 0.2013724f, 0.2128139f, 0.2249055f, 0.2376840f, 0.2511886f, 0.2654606f, 0.2805434f, 0.2964831f, 0.3133286f,
	0.3311311f, 0.3499452f, 0.3698282f, 0.3908409f, 0.4130475f, 0.4365158f, 0.4613176f, 0.4875285f, 0.5152286f, 0.5445027f,
	0.5754399f, 0.6081350f, 0.6426877f, 0.6792036f, 0.7177943f, 0.7585776f, 0.8016781f, 0.8472274f, 0.8953648f, 0.9462372f,
	1.0000000f
};

static bool hasSubstr(const char *hay, const char *needle)
{
	if (!hay || !needle) return false;
	size_t nlen = strlen(needle);
	if (nlen == 0) return true;
	for (const char *p = hay; *p; ++p) {
		if (strncmp(p, needle, nlen) == 0)
			return true;
	}
	return false;
}

static int harmanSysctlInt(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int v = *static_cast<int *>(arg1);
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || !req->newptr)
		return err;
	if (arg1 == &gVoodooHarmanDspEnable) {
		if (v != 0 && v != 1)
			return EINVAL;
	} else if (arg1 == &gVoodooHarmanDspGain) {
		if (v < 20 || v > 150)
			return EINVAL;
	}
	*static_cast<int *>(arg1) = v;
	return 0;
}

SYSCTL_PROC(_debug, OID_AUTO, voodoohda_dsp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gVoodooHarmanDspEnable, 0, harmanSysctlInt, "I",
            "1 = enable Legion Pro 5 HARMAN speaker DSP, 0 = bypass");
SYSCTL_PROC(_debug, OID_AUTO, voodoohda_dsp_gain, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gVoodooHarmanDspGain, 0, harmanSysctlInt, "I",
            "Legion Pro 5 HARMAN DSP makeup gain percent (20..150)");

#define SAMPLE_CHANNELS		2	// forced stereo quirk is always enabled

#define SAMPLE_OFFSET		64	// note: these values definitely need to be tweaked
#define SAMPLE_LATENCY		32

//extern const char * const gDeviceTypes[], * const gConnTypes[];

#define kVoodooHDAPortSubTypeBase		'voo\x40'
#define VOODOO_OSS_TO_SUBTYPE(type)		(kVoodooHDAPortSubTypeBase + 1 + type)
#define VOODOO_SUBTYPE_TO_OSS(type)		(type - 1 - kVoodooHDAPortSubTypeBase)

/******************************************************************************************/
/******************************************************************************************/

#define logMsg(fmt, args...)	if(mVerbose>0)\
		messageHandler(kVoodooHDAMessageTypeGeneral, fmt, ##args)
#define errorMsg(fmt, args...)	messageHandler(kVoodooHDAMessageTypeError, fmt, ##args)
#define dumpMsg(fmt, args...)	messageHandler(kVoodooHDAMessageTypeDump, fmt, ##args)

__attribute__((visibility("hidden")))
void VoodooHDAEngine::messageHandler(UInt32 type, const char *format, ...)
{
	va_list args;
	va_start(args, format);
	if (mDevice)
		mDevice->messageHandler(type, format, args);
	else if (mVerbose >= 1)
		vprintf(format, args);
	va_end(args);
}

bool    VoodooHDAEngine::driverDesiresHiResSampleIntervals(void) { return false;}

/******************************************************************************************/
/******************************************************************************************/
//const AbsoluteTime AbsoluteTime_zero = 0;
bool VoodooHDAEngine::initWithChannel(Channel *channel)
{
	bool result = false;

//	logMsg("VoodooHDAEngine[%p]::init\n", this);

	if (!channel || !super::init(NULL))
		goto done;

	mChannel = channel;
	mIsInternalSpeaker = false;
	resetSpeakerDsp();

	result = true;
done:
	return result;
}

void VoodooHDAEngine::free()
{
//	logMsg("VoodooHDAEngine[%p]::free\n", this);

	RELEASE(mStream);

	RELEASE(mSelControl);

	mDevice = NULL;

	super::free();
}

static
UInt32 pinConfigToSelection(UInt32 pinConfig)
{
	switch (pinConfig & HDA_CONFIG_DEFAULTCONF_DEVICE_MASK) {
		case HDA_CONFIG_DEFAULTCONF_DEVICE_LINE_OUT:
		case HDA_CONFIG_DEFAULTCONF_DEVICE_LINE_IN:
			return kIOAudioSelectorControlSelectionValueLine;
		case HDA_CONFIG_DEFAULTCONF_DEVICE_SPEAKER:
			return kIOAudioSelectorControlSelectionValueExternalSpeaker;
		case HDA_CONFIG_DEFAULTCONF_DEVICE_HP_OUT:
			return kIOAudioSelectorControlSelectionValueHeadphones;
		case HDA_CONFIG_DEFAULTCONF_DEVICE_CD:
			return kIOAudioSelectorControlSelectionValueCD;
		case HDA_CONFIG_DEFAULTCONF_DEVICE_SPDIF_OUT:
		case HDA_CONFIG_DEFAULTCONF_DEVICE_SPDIF_IN:
			return kIOAudioSelectorControlSelectionValueSPDIF;
		case HDA_CONFIG_DEFAULTCONF_DEVICE_DIGITAL_OTHER_OUT:
		case HDA_CONFIG_DEFAULTCONF_DEVICE_DIGITAL_OTHER_IN:
			return kIOAudioDeviceTransportTypeHdmi;
		case HDA_CONFIG_DEFAULTCONF_DEVICE_MIC_IN:
			return kIOAudioSelectorControlSelectionValueExternalMicrophone;
		default:
			return kIOAudioSelectorControlSelectionValueNone;
	}
}

static
UInt32 selectionAndDirectionToTerminalType(UInt32 selection, IOAudioStreamDirection direction)
{
	switch (selection) {
		case kIOAudioSelectorControlSelectionValueLine:
			return EXTERNAL_LINE_CONNECTOR;
		case kIOAudioSelectorControlSelectionValueExternalSpeaker:
			return OUTPUT_DESKTOP_SPEAKER;
		case kIOAudioSelectorControlSelectionValueHeadphones:
			return OUTPUT_HEADPHONES;
		case kIOAudioSelectorControlSelectionValueCD:
			return EMBEDDED_CD_PLAYER;
		case kIOAudioSelectorControlSelectionValueSPDIF:
			return EXTERNAL_SPDIF_INTERFACE;
		case kIOAudioSelectorControlSelectionValueExternalMicrophone:
			return INPUT_DESKTOP_MICROPHONE;
		case kIOAudioDeviceTransportTypeDisplayPort:
		case kIOAudioDeviceTransportTypeHdmi:
			return EXTERNAL_DIGITAL_AUDIO_INTERFACE;
	}
	return direction == kIOAudioStreamDirectionInput ? INPUT_NULL : OUTPUT_NULL;
}

__attribute__((visibility("hidden")))
const char *VoodooHDAEngine::getPortName()
{
	UInt32 numDacs;
	bool did_lock;
	nid_t dacNid, outputNid;
	Widget *widget;
	AudioAssoc *assoc;

	if (mPortName)
		return mPortName;

	/*
	 * Allow to be called while mDevice is already locked
	 */
	did_lock = mDevice->trylock(__FUNCTION__);

	for (numDacs = 0; (numDacs < 16) && (mChannel->io[numDacs] != -1); numDacs++){
		//Slice - to trace
/*		if (mVerbose > 2) {
			logMsg(" io[%d] in assoc %d = %d\n", (int)numDacs, (int)mChannel->assocNum, (int)mChannel->io[numDacs]);
		}*/
	}
	if (numDacs == 0)
		goto done;
	if (numDacs > 1 && mChannel->caps.channels > 2) {
		switch (mChannel->caps.channels) {
			case 4:
				mPortName = "4CH (Green+Black Rear)";
				mPortType = kIOAudioSelectorControlSelectionValueLine;
				break;
			case 6:
				mPortName = "5.1CH (Green+Orange+Black Rear)";
				mPortType = kIOAudioSelectorControlSelectionValueLine;
				break;
			case 8:
				mPortName = "7.1CH (Green+Orange+Black+Grey Rear)";
				mPortType = kIOAudioSelectorControlSelectionValueLine;
				break;
			default:
			    mPortName = "Complex output";
				break;
		}
		goto done;
	}
	
	dacNid = mChannel->io[0];

	assoc = &mChannel->funcGroup->audio.assocs[mChannel->assocNum];
	outputNid = -1;
	for (int n = 0; (n < 16) && assoc->dacs[n]; n++)
		if (assoc->dacs[n] == dacNid)
			outputNid = assoc->pins[n];
	if (outputNid == -1)
		goto done;

	widget = mDevice->widgetGet(mChannel->funcGroup, outputNid);
	if (!widget)
		goto done;

	//Slice - advanced PinName
	{
		const char *pinName = &widget->name[5];
		/* Use codec name (e.g. "Realtek ALC897", "Intel Raptor Lake HDMI")
		 * instead of controller name — the controller name is the same for
		 * all codecs on the same HDA bus, which is misleading when Realtek
		 * analog outputs show as "Intel: Headphones". */
		const char *codecName = NULL;
		if (mChannel->funcGroup && mChannel->funcGroup->codec)
			codecName = VoodooHDADevice::findCodecName(mChannel->funcGroup->codec);
		if (!codecName)
			codecName = mDevice->mControllerName;
		if (codecName) {
			snprintf(mPortNameBuf, sizeof(mPortNameBuf), "%s: %s", codecName, pinName);
			mPortName = mPortNameBuf;
		} else {
			mPortName = pinName;
		}
	}
	mPortType = pinConfigToSelection(widget->pin.config);
done:
	if (did_lock)
		mDevice->unlock(__FUNCTION__);

	if (!mPortName)
		mPortName = "Not connected";
	if (!mPortType)
		mPortType = kIOAudioSelectorControlSelectionValueNone;
	
	return mPortName;
}
/*
const char *VoodooHDAEngine::getDescription(char* callerBuffer, unsigned length)
{
	if (!callerBuffer)
		return 0;
	PcmDevice *pcmDevice = mChannel->pcmDevice;
	snprintf(callerBuffer, length, "%s PCM #%d", (pcmDevice->digital ? "Digital" : "Analog"),
			 pcmDevice->index);
	return callerBuffer;
}

void VoodooHDAEngine::identifyPaths()
{
	IOAudioStreamDirection direction = getEngineDirection();
	FunctionGroup *funcGroup = mChannel->funcGroup;

	for (int i = funcGroup->startNode; i < funcGroup->endNode; i++) {
		Widget *widget;
		UInt32 config;
		const char *devType, *connType;

		widget = mDevice->widgetGet(funcGroup, i);
		if (!widget || widget->enable == 0)
			continue;
		if (((direction == kIOAudioStreamDirectionOutput) &&
				(widget->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)) ||
				((direction == kIOAudioStreamDirectionInput) &&
				(widget->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_AUDIO_INPUT)))
			continue;
		if (widget->bindAssoc != mChannel->assocNum)
			continue;
		config = widget->pin.config;
		devType = gDeviceTypes[HDA_CONFIG_DEFAULTCONF_DEVICE(config)];
		connType = gConnTypes[HDA_CONFIG_DEFAULTCONF_CONNECTIVITY(config)];
    if (mVerbose > 3) {
      logMsg("[nid %d] devType = %s, connType = %s\n", i, devType, connType);
    }
	}
}

UInt32 VoodooHDAEngine::getNumCtls(UInt32 dev)
{
	UInt32 numCtls = 0;
	AudioControl *control;

	for (int i = 0; (control = mDevice->audioCtlEach(mChannel->funcGroup, i)); i++) {
		if ((control->enable == 0) || !(control->ossmask & (1 << dev)))
			continue;
		if (!((control->widget->bindAssoc == mChannel->assocNum) || (control->widget->bindAssoc == -2)))
			continue;
		numCtls++;
	}

	return numCtls;
}
*/
__attribute__((visibility("hidden")))
UInt64 VoodooHDAEngine::getMinMaxDb(UInt32 mask)
{
	AudioControl *control;
	IOFixed minDb, maxDb;

	minDb = ~0L;
	maxDb = ~0L;

	// xxx: we currently use the values from the first found control (ie. amplifier settings)

	for (int i = 0; (control = mDevice->audioCtlEach(mChannel->funcGroup, i)); i++) {
		if ((control->enable == 0) || !(control->ossmask & mask))
			continue;
		if (!((control->widget->bindAssoc == mChannel->assocNum) || (control->widget->bindAssoc == -2)))
			continue;
		if (control->step <= 0)
			continue;
		minDb = ((0 - control->offset) * (control->size + 1) / 4) << 16;
		maxDb = ((control->step - control->offset) * (control->size + 1) / 4) << 16;
		break;
	}

	return ((UInt64) minDb << 32) | maxDb;
}

__attribute__((visibility("hidden")))
bool VoodooHDAEngine::haveDigitalMuteControl(UInt32 mask)
{
	AudioControl *control;

	for (int i = 0; (control = mDevice->audioCtlEach(mChannel->funcGroup, i)); i++) {
		if ((control->enable == 0) || !(control->ossmask & mask))
			continue;
		if (!((control->widget->bindAssoc == mChannel->assocNum) || (control->widget->bindAssoc == -2)))
			continue;
		if (control->mute)
			return true;
	}

	return false;
}


/*
bool VoodooHDAEngine::validateOssDev(int ossDev)
{
	return ((ossDev >= 0) && (ossDev < SOUND_MIXER_NRDEVICES));
}

const char *VoodooHDAEngine::getOssDevName(int ossDev)
{
	if (validateOssDev(ossDev))
		return gOssDeviceTypes[ossDev];
	else
		return "invalid";
}

void VoodooHDAEngine::setActiveOssDev(int ossDev)
{
	logMsg("setting active OSS device: %d (%s)\n", ossDev, getOssDevName(ossDev));
	ASSERT(validateOssDev(ossDev));
	mActiveOssDev = ossDev;
}

int VoodooHDAEngine::getActiveOssDev()
{
	int ossDev = mActiveOssDev;
	logMsg("active OSS device: %d (%s)\n", ossDev, getOssDevName(ossDev));
	ASSERT(validateOssDev(ossDev));
	return ossDev;
}
*/
bool VoodooHDAEngine::initHardware(IOService *provider)
{
	bool result = false;

	logMsg("VoodooHDAEngine[%p]::initHardware\n", this);

	if (!super::initHardware(provider)) {
		errorMsg("error: IOAudioEngine::initHardware failed\n");
		goto done;
	}
	mDevice = OSDynamicCast(VoodooHDADevice, provider);
	ASSERT(mDevice);

	mVerbose = mDevice->mVerbose;
	getPortName();

	logMsg("setDesc portName = %s\n", mPortName);
	setDescription(mPortName);

	setSampleOffset(SAMPLE_OFFSET);
	setInputSampleOffset(SAMPLE_OFFSET);
	setSampleLatency(SAMPLE_LATENCY);
	if (version_major > 10)			/* newer than SnowLeopard */
 	  setClockIsStable(true);
	else
	  setProperty(kIOAudioEngineClockIsStableKey, 1ULL, 32U);

	if (!createAudioStream()) {
		errorMsg("error: createAudioStream failed\n");
		goto done;
	}
	emptyStream = true;
	mUseSoftVolume = false;
	mSoftMuted = false;
	mSoftGainL = 1.0f;
	mSoftGainR = 1.0f;
	if (!createAudioControls()) {
		errorMsg("error: createAudioControls failed\n");
		goto done;
	}
	mChannel->vectorize  = mDevice->vectorize;
	mChannel->noiseLevel = mDevice->noiseLevel;
	mChannel->useStereo  = mDevice->useStereo;
	mChannel->StereoBase = mDevice->StereoBase;

	if (!gHarmanSysctlRegistered) {
		sysctl_register_oid(&sysctl__debug_voodoohda_dsp);
		sysctl_register_oid(&sysctl__debug_voodoohda_dsp_gain);
		gHarmanSysctlRegistered = true;
	}
	mIsInternalSpeaker = false;
	updateHarmanDspTarget();
	
	result = true;
done:
	if (!result)
		stop(provider);

	return result;
}

__attribute__((visibility("hidden")))
bool VoodooHDAEngine::createAudioStream()
{
	bool result = false;
	bool isDigital;
	IOAudioStreamDirection direction;
	IOAudioSampleRate minSampleRate, maxSampleRate;
	UInt8 *sampleBuffer;
	UInt32 channels;

	ASSERT(!mStream);

//	logMsg("VoodooHDAEngine[%p]::createAudioStream\n", this);

//	logMsg("recDevMask: 0x%lx, devMask: 0x%lx\n", mChannel->pcmDevice->recDevMask,
//			mChannel->pcmDevice->devMask);

	direction = getEngineDirection();

//	logMsg("formats: ");
//	for (UInt32 n = 0; (n < 8) && mChannel->formats[n]; n++)
//		logMsg("0x%lx ", mChannel->formats[n]);
//	logMsg("\n");

	if (!HDA_PARAM_SUPP_STREAM_FORMATS_PCM(mChannel->supStreamFormats)) {
		errorMsg("error: channel doesn't support PCM stream format\n");
		goto done;
	}

//	logMsg("sample rates: ");
//	for (UInt32 n = 0; (n < 16) && mChannel->pcmRates[n]; n++)
//		logMsg("%ld ", mChannel->pcmRates[n]);
//	logMsg("(min: %ld, max: %ld)\n", mChannel->caps.minSpeed, mChannel->caps.maxSpeed);

//	ASSERT(mChannel->caps.minSpeed);
//	ASSERT(mChannel->caps.maxSpeed);
//	ASSERT(mChannel->caps.minSpeed <= mChannel->caps.maxSpeed);

	minSampleRate.whole = mChannel->caps.minSpeed;
	minSampleRate.fraction = 0;
	maxSampleRate.whole = mChannel->caps.maxSpeed;
	maxSampleRate.fraction = 0;
	channels = mChannel->caps.channels;

	/*
	 * HDMI/DP monitors typically support only 2-channel stereo.
	 * ATI codecs report 8 channels per association but sending 8ch
	 * to a 2ch sink produces noise.  Cap to 2 for digital outputs.
	 * (AV receivers with 5.1/7.1 can be supported later via ELD.)
	 */
	isDigital = (mChannel->funcGroup->audio.assocs[mChannel->assocNum].digital != 0);
	if (isDigital && channels > 2)
		channels = 2;

	logMsg("(min: %ld, max: %ld) channels=%d%s\n", (long int)mChannel->caps.minSpeed, (long int)mChannel->caps.maxSpeed, (int)channels, isDigital ? " (digital, capped to 2)" : "");
	sampleBuffer = (UInt8 *) mChannel->buffer->virtAddr;
	mBufferSize = HDA_BUFSZ_MAX; // hardcoded in pcmAttach()
    if (!createAudioStream(direction, sampleBuffer, mBufferSize, mChannel->pcmRates,
                           mChannel->supPcmSizeRates, mChannel->supStreamFormats, channels)) {
		errorMsg("error: createAudioStream failed channels=%d\n", (int)channels);
		goto done;
	}
	publishChannelLayout(direction, channels);
	result = true;
done:
	return result;
}

__attribute__((visibility("hidden")))
bool VoodooHDAEngine::createAudioStream(IOAudioStreamDirection direction, void *sampleBuffer,
		UInt32 sampleBufferSize, UInt32 *pcmRates,
		UInt32 supPcmSizeRates, UInt32 supStreamFormats, UInt32 channels)
{
	bool result = false;
	bool isDigital;
	UInt32 defaultSampleRate = 0U;

	IOAudioStreamFormat format = {
		channels,										// number of channels
		0,                                              // sample format (to be filled in)
		kIOAudioStreamNumericRepresentationSignedInt,	// numeric format
		0,												// bit depth (to be filled in)
		0,												// bit width (to be filled in)
		kIOAudioStreamAlignmentLowByte,					// low byte aligned
		kIOAudioStreamByteOrderLittleEndian,			// little endian
		true,											// format is mixable
		0												// driver-defined tag
	};

    IOAudioStreamFormatExtension formatEx = {
		kFormatExtensionCurrentVersion,					// version
		0,                                              // flags
		0,											    // frames per packet (to be filled in)
		0												// bytes per packet (to be filled in)
	};
    
    IOAudioSampleRate sampleRate = {
        0,
        0
    };
    
	ASSERT(!mStream);

//	logMsg("VoodooHDAEngine[%p]::createAudioStream(%d, %p, %ld)\n", this, direction, sampleBuffer,
//			sampleBufferSize);

	mStream = new IOAudioStream;
	if (!mStream->initWithAudioEngine(this, direction, 1)) {
		errorMsg("error: IOAudioStream::initWithAudioEngine failed\n");
		goto done;
	}

	mStream->setSampleBuffer(sampleBuffer, sampleBufferSize); // also creates mix buffer
	isDigital = (mChannel->funcGroup->audio.assocs[mChannel->assocNum].digital != 0);

    for(int i = 0; pcmRates[i]; i++) {
        sampleRate.whole = pcmRates[i];
		if (sampleRate.whole <= 48000U && defaultSampleRate < sampleRate.whole)
			defaultSampleRate = sampleRate.whole;
		/*
		 * Raw AC3 is packetized in 1536-sample-frame packets.
		 *   - packets are made of 16-bit words, big endian.
		 *   - allowed sample rate for target audio is 32 KHz, 44.1 KHz or 48 KHz.
		 *   - supports multichannel.
		 *   - packet size is bitrate and sample-rate dependent.  Varies from 128 bytes to 3840 bytes.
		 * AC3 is encapsulated in S/PDIF based on IEC 61937 as follows
		 *   - Uses 16-bit sample depth, little endian (byte order is reversed during encapsulation.)
		 *   - Has an 8-byte header, followed by the raw AC3 packet, padded with zeros to a fill a
		 *     pseudo linear-PCM span of 1536 sample-frames.
		 *   - Using 16-bit sample depth, 2-channel gives 4 bytes/sample-frame, which allows up to
		 *     6144 bytes - enough to fit in all sized AC3 packets.
		 *   - The standard allows using twice or 4-times the audio sample rate, but we use the same
		 *     sample rate, since it can fit all sized AC3 packets.
		 *   - Client must deliver AC3 encapsulated in S/PDIF (encapsulation is not done in clipOutputSamples).
		 */
        if(HDA_PARAM_SUPP_STREAM_FORMATS_AC3(supStreamFormats) && sampleRate.whole >= 32000U && sampleRate.whole <= 48000U) {
            format.fNumChannels = 2;
            format.fBitDepth = 16;
            format.fBitWidth = 16;
            format.fSampleFormat = kIOAudioStreamSampleFormat1937AC3;
            formatEx.fFramesPerPacket = 1536;
            formatEx.fBytesPerPacket = formatEx.fFramesPerPacket * format.fNumChannels * (format.fBitWidth / 8);
            format.fIsMixable = false;
            mStream->addAvailableFormat(&format, &formatEx, &sampleRate, &sampleRate);
            format.fNumChannels = channels;
        }
        format.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
        formatEx.fFramesPerPacket = 1;
		format.fIsMixable = true;
	if (HDA_PARAM_SUPP_PCM_SIZE_RATE_16BIT(supPcmSizeRates)) {
		format.fBitDepth = 16;
		format.fBitWidth = 16;
            formatEx.fBytesPerPacket = format.fNumChannels * (format.fBitWidth / 8);
            mStream->addAvailableFormat(&format, &formatEx, &sampleRate, &sampleRate);
	}
	if (HDA_PARAM_SUPP_PCM_SIZE_RATE_24BIT(supPcmSizeRates)) {
		format.fBitDepth = 24;
		format.fBitWidth = 32;
            formatEx.fBytesPerPacket = format.fNumChannels * (format.fBitWidth / 8);
            mStream->addAvailableFormat(&format, &formatEx, &sampleRate, &sampleRate);
	} else if (HDA_PARAM_SUPP_PCM_SIZE_RATE_20BIT(supPcmSizeRates)) {
		format.fBitDepth = 20;
		format.fBitWidth = 32;
            formatEx.fBytesPerPacket = format.fNumChannels * (format.fBitWidth / 8);
            mStream->addAvailableFormat(&format, &formatEx, &sampleRate, &sampleRate);
	}
		/*
		 * S/PDIF supports 16 - 24 bit sample depths.  32-bit sample depth is used
		 *   for "Software-formatted S/PDIF" as explained in the HDA specification
		 *   section 7.3.3.9.  A 32-bit word in S/PDIF consists of
		 *   - 4 bit preamble
		 *   - 24 bit sample
		 *   - 4 bits of valid/channel-status/user-defined/parity as explained in IEC 60958-3.
		 * If a bit depth of 16 - 24 is chosen, the codec formats the S/PDIF overhead bits
		 *   by itself ("Codec-Formatted S/PDIF").  If a 32-bit depth is used, software
		 *   is expected to generate the overhead bits.  Since clipOutputSamples does not
		 *   do this, but treats the whole 32 bits as an audio sample, don't support
		 *   32-bit depth in digital channels.
		 */
	if (!isDigital && HDA_PARAM_SUPP_PCM_SIZE_RATE_32BIT(supPcmSizeRates)) {
		format.fBitDepth = 32;
		format.fBitWidth = 32;
            formatEx.fBytesPerPacket = format.fNumChannels * (format.fBitWidth / 8);
            mStream->addAvailableFormat(&format, &formatEx, &sampleRate, &sampleRate);
        }
	}
        
	if (!format.fBitDepth || !format.fBitWidth) {
		errorMsg("error: couldn't find supported bit depth (16, 24, or 32-bit)\n");
		goto done;
    }

	sampleRate.whole = defaultSampleRate;
	setSampleRate(&sampleRate);

	addAudioStream(mStream);

	mStream->setFormat(&format, &formatEx); // set widest format as default

	mStream->setTerminalType(selectionAndDirectionToTerminalType(mPortType, direction));

	result = true;
done:
	RELEASE(mStream);

	return result;
}

__attribute__((visibility("hidden")))
bool VoodooHDAEngine::publishChannelLayout(IOAudioStreamDirection direction, UInt32 channels)
{
	OSArray* layout;
	OSNumber* n = NULL;

	if (!channels || channels > 8U)
		return false;
	layout = OSArray::withCapacity(channels);
	if (!layout)
		return false;
	if (channels >= 1U) {
		n = OSNumber::withNumber(kIOAudioChannelLabel_Left, 32);
		if (!n || !layout->setObject(n))
			goto error;
		n->release();
	}
	if (channels >= 2U) {
		n = OSNumber::withNumber(kIOAudioChannelLabel_Right, 32);
		if (!n || !layout->setObject(n))
			goto error;
		n->release();
	}
	if (channels >= 5U) {
		n = OSNumber::withNumber(kIOAudioChannelLabel_Center, 32);
		if (!n || !layout->setObject(n))
			goto error;
		n->release();
		n = OSNumber::withNumber(kIOAudioChannelLabel_LFEScreen, 32);
		if (!n || !layout->setObject(n))
			goto error;
		n->release();
		n = OSNumber::withNumber(kIOAudioChannelLabel_LeftSurround, 32);
		if (!n || !layout->setObject(n))
			goto error;
		n->release();
		if (channels >= 6U) {
			n = OSNumber::withNumber(kIOAudioChannelLabel_RightSurround, 32);
			if (!n || !layout->setObject(n))
				goto error;
			n->release();
		}
		if (channels >= 7U) {
			n = OSNumber::withNumber(kIOAudioChannelLabel_RearSurroundLeft, 32);
			if (!n || !layout->setObject(n))
				goto error;
			n->release();
		}
		if (channels >= 8U) {
			n = OSNumber::withNumber(kIOAudioChannelLabel_RearSurroundRight, 32);
			if (!n || !layout->setObject(n))
				goto error;
			n->release();
		}
	} else {
		if (channels >= 3U) {
			n = OSNumber::withNumber(kIOAudioChannelLabel_LeftSurround, 32);
			if (!n || !layout->setObject(n))
				goto error;
			n->release();
		}
		if (channels >= 4U) {
			n = OSNumber::withNumber(kIOAudioChannelLabel_RightSurround, 32);
			if (!n || !layout->setObject(n))
				goto error;
			n->release();
		}
	}
	n = NULL;
	if (!setProperty((direction == kIOAudioStreamDirectionInput ?
					  kIOAudioEngineInputChannelLayoutKey :
					  kIOAudioEngineOutputChannelLayoutKey),
					 layout))
		goto error;
	layout->release();
	return true;

error:
	if (n)
		n->release();
	layout->release();
	return false;
}

__attribute__((visibility("hidden")))
IOAudioStreamDirection VoodooHDAEngine::getEngineDirection()
{
	IOAudioStreamDirection direction;

	if (mChannel->direction == PCMDIR_PLAY) {
		ASSERT(mChannel->pcmDevice->playChanId >= 0);
		direction = kIOAudioStreamDirectionOutput;
	} else if (mChannel->direction == PCMDIR_REC) {
		ASSERT(mChannel->pcmDevice->recChanId >= 0);
		direction = kIOAudioStreamDirectionInput;
	} else {
		BUG("invalid direction");
	}
	
	if (mStream)
		ASSERT(mStream->getDirection() == direction);

	return direction;
}

__attribute__((visibility("hidden")))
int VoodooHDAEngine::getEngineId()
{
	if (getEngineDirection() == kIOAudioStreamDirectionOutput)
		return mChannel->pcmDevice->playChanId;
	else
		return mChannel->pcmDevice->recChanId;
}

IOReturn VoodooHDAEngine::performAudioEngineStart()
{
	resetSpeakerDsp();
	takeTimeStamp(false);
	mDevice->channelStart(mChannel);

	return kIOReturnSuccess;
}

void VoodooHDAEngine::updateHarmanDspTarget()
{
	bool want = false;
	if (mChannel && mChannel->funcGroup &&
	    mChannel->funcGroup->nodeType == HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO &&
	    getEngineDirection() == kIOAudioStreamDirectionOutput &&
	    mChannel->funcGroup->audio.assocs[mChannel->assocNum].digital == 0 &&
	    mPortName && hasSubstr(mPortName, "Speaker") &&
	    !hasSubstr(mPortName, "External") && !hasSubstr(mPortName, "Line")) {
		want = true;
	}
	if (want != mIsInternalSpeaker) {
		mIsInternalSpeaker = want;
		resetSpeakerDsp();
		IOLog("VoodooHDA HarmanDSP: %s on engine %p (%s)\n",
		      want ? "armed" : "disarmed", this, mPortName ? mPortName : "(null)");
	}
}

void VoodooHDAEngine::resetSpeakerDsp()
{
	bzero(mDspHist, sizeof(mDspHist));
	mDspPos = 0;
	mDspEnv = 0.0f;
	mDspExpectedFrame = 0;
}

void VoodooHDAEngine::processSpeakerDsp(const float *inInterleaved, float *outInterleaved, UInt32 numFrames)
{
	int gainPct = gVoodooHarmanDspGain;
	if (gainPct < 20) gainPct = 20;
	if (gainPct > 150) gainPct = 150;
	const float gain = (float)gainPct * 0.01f;
	const float *fir = kLegionHarmanFir;
	UInt32 pos = mDspPos;
	float env = mDspEnv;

	for (UInt32 n = 0; n < numFrames; ++n) {
		mDspHist[0][pos] = inInterleaved[n * 2];
		mDspHist[1][pos] = inInterleaved[n * 2 + 1];

		float accL = 0.0f;
		float accR = 0.0f;
		UInt32 k = 0;
		for (SInt32 idx = (SInt32)pos; idx >= 0; --idx, ++k) {
			const float c = fir[k];
			accL += mDspHist[0][idx] * c;
			accR += mDspHist[1][idx] * c;
		}
		for (SInt32 idx = LEGION_HARMAN_FIR_TAPS - 1; k < LEGION_HARMAN_FIR_TAPS; --idx, ++k) {
			const float c = fir[k];
			accL += mDspHist[0][idx] * c;
			accR += mDspHist[1][idx] * c;
		}
		pos = (pos + 1) & (LEGION_HARMAN_FIR_TAPS - 1);

		float yL = accL * gain;
		float yR = accR * gain;
		float absL = (yL < 0.0f) ? -yL : yL;
		float absR = (yR < 0.0f) ? -yR : yR;
		float peak = (absL > absR) ? absL : absR;

		if (peak > env)
			env = 0.25f * env + 0.75f * peak;
		else
			env = 0.9994f * env + 0.0006f * peak;

		if (env > 0.85f) {
			float excess = env - 0.85f;
			float target = 0.85f + (0.14f * excess) / (0.14f + excess);
			float sc = target / env;
			yL *= sc;
			yR *= sc;
		}

		if (yL > 0.995f) yL = 0.995f;
		else if (yL < -0.995f) yL = -0.995f;
		if (yR > 0.995f) yR = 0.995f;
		else if (yR < -0.995f) yR = -0.995f;

		outInterleaved[n * 2] = yL;
		outInterleaved[n * 2 + 1] = yR;
	}

	mDspPos = pos;
	mDspEnv = env;
}

IOReturn VoodooHDAEngine::performAudioEngineStop()
{
//	logMsg("VoodooHDAEngine[%p]::performAudioEngineStop\n", this);

	mDevice->channelStop(mChannel);
  // Дренаж аппаратного FIFO перед выключением
  //IODelay(500);

	return kIOReturnSuccess;
}
	
UInt32 VoodooHDAEngine::getCurrentSampleFrame()
{
	return (mDevice->channelGetPosition(mChannel) / mSampleSize);
}

IOReturn VoodooHDAEngine::performFormatChange(IOAudioStream *audioStream,
											  const IOAudioStreamFormat *newFormat,
											  const IOAudioSampleRate *newSampleRate)
{
	IOReturn result = kIOReturnError;
	int setResult;
	UInt32 ossFormat;

	// ASSERT(audioStream == mStream);

	logMsg("VoodooHDAEngine[%p]::peformFormatChange(%p, %p, %p)\n", this, audioStream, newFormat,
			newSampleRate);

	if (!newSampleRate)
		newSampleRate = getSampleRate();
	if (!newFormat && !newSampleRate) {
		errorMsg("warning: performFormatChange(%p) called with no effect\n", audioStream);
		return kIOReturnSuccess;
	}

  if (newFormat) {
    int channels = newFormat->fNumChannels;
    if(!channels) {
      channels = 2;
    }
    
    ossFormat = AFMT_STEREO;
    if (newFormat->fSampleFormat == kIOAudioStreamSampleFormat1937AC3) {
      ossFormat = AFMT_AC3;
    } else if (channels == 4) {
      ossFormat = SND_FORMAT(0, 4, 0);
    } else if (channels == 6) {
      ossFormat = SND_FORMAT(0, 6, 1);
    } else if (channels == 8) {
      ossFormat = SND_FORMAT(0, 8, 1);
    }
    
    ASSERT(newFormat->fNumericRepresentation == kIOAudioStreamNumericRepresentationSignedInt);
    ASSERT(newFormat->fAlignment == kIOAudioStreamAlignmentLowByte);
    ASSERT(newFormat->fByteOrder == kIOAudioStreamByteOrderLittleEndian);
    
    if(ossFormat != AFMT_AC3) {
      switch (newFormat->fBitDepth) {
        case 16:
          ASSERT(newFormat->fBitWidth == 16);
          ossFormat |= AFMT_S16_LE;
          mChannel->bit16 = 1; 
          break;
        case 20:
          ASSERT(newFormat->fBitWidth == 32);
          ossFormat |= AFMT_S32_LE;
          mChannel->bit32 = 2;
          break;
        case 24:
          ASSERT(newFormat->fBitWidth == 32);
          ossFormat |= AFMT_S32_LE;
          mChannel->bit32 = 3;
          break;
        case 32:
          ASSERT(newFormat->fBitWidth == 32);
          ossFormat |= AFMT_S32_LE;
          mChannel->bit32 = 4;
          break;
        default:
          BUG("unsupported bit depth");
          //        goto done;
      }
    }
    //IOLog("ossFormat=%08x\n", (unsigned int)ossFormat);
    
    setResult = mDevice->channelSetFormat(mChannel, ossFormat);
    logMsg("channelSetFormat(0x%08lx) for channel %d returned %d\n",
           static_cast<long unsigned int>(ossFormat), getEngineId(), setResult);
    if (setResult != 0) {
      errorMsg("error: couldn't set format 0x%lx (%d-bit depth)\n",
               (long unsigned int)ossFormat, newFormat->fBitDepth);
      goto done;
    }
    
    ASSERT(mBufferSize);
    mSampleSize = channels * (newFormat->fBitWidth / 8);
    mNumSampleFrames = mBufferSize / mSampleSize;
    mChannel->slack = static_cast<UInt16>(mBufferSize - mNumSampleFrames * mSampleSize);
    setNumSampleFramesPerBuffer(mNumSampleFrames);
    
    logMsg("buffer size: %ld, channels: %d, bit depth: %d, # samp. frames: %ld\n", (long int)mBufferSize,
           channels, newFormat->fBitDepth, (long int)mNumSampleFrames);
  }
  
	if (newSampleRate) {
		setResult = mDevice->channelSetSpeed(mChannel, newSampleRate->whole);
//		logMsg("channelSetSpeed(%ld) for channel %d returned %d\n", newSampleRate->whole, getEngineId(),
//				setResult);
		if ((UInt32) setResult != newSampleRate->whole) {
			errorMsg("error: couldn't set sample rate %ld\n", (long int)newSampleRate->whole);
			goto done;
		}
	}

	result = kIOReturnSuccess;
done:
	return result;
}

static
IOReturn SelectorChanged(OSObject*, IOAudioControl*, SInt32, SInt32)
{
	return kIOReturnSuccess;
}

__attribute__((visibility("hidden")))
bool VoodooHDAEngine::createAudioControls()
{
	bool			result = false;
	IOAudioControl	*control;
	IOAudioStreamDirection direction;
	UInt32			usage;
	UInt64			minMaxDb;
	IOFixed			minDb,
					maxDb;
	int				initOssDev, initOssMask, idupper;
	direction = getEngineDirection();
	if (direction == kIOAudioStreamDirectionOutput) {
		usage = kIOAudioControlUsageOutput;
		initOssDev = SOUND_MIXER_VOLUME;
		initOssMask = SOUND_MASK_VOLUME;
	}	
	else if (direction == kIOAudioStreamDirectionInput) {
		usage = kIOAudioControlUsageInput;
		initOssDev = SOUND_MIXER_MIC;
		initOssMask = SOUND_MASK_MIC | SOUND_MASK_MONITOR;
	}
	else {
		errorMsg("uknown direction\n");
		goto Done;
	}

	idupper = mChannel->streamId << 16;

	if (mChannel->funcGroup->audio.assocs[mChannel->assocNum].digital) {
		if (direction == kIOAudioStreamDirectionOutput) {
			mUseSoftVolume = true;
			mSoftMuted = false;
			mSoftGainL = 1.0f;
			mSoftGainR = 1.0f;
			oldOutVolumeLeft = 100;
			oldOutVolumeRight = 100;
			minDb = static_cast<IOFixed>(static_cast<unsigned>(-48) << 16);
			maxDb = 0;

			control = IOAudioLevelControl::createVolumeControl(100, 0, 100, minDb, maxDb,
															   kIOAudioControlChannelIDDefaultLeft,
															   kIOAudioControlChannelNameLeft,
															   idupper | 0U, usage);
			if (!control) {
				errorMsg("error: createVolumeControl failed\n");
				goto Done;
			}
			control->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)volumeChangeHandler, this);
			this->addDefaultAudioControl(control);
			control->release();

			control = IOAudioLevelControl::createVolumeControl(100, 0, 100, minDb, maxDb,
															   kIOAudioControlChannelIDDefaultRight,
															   kIOAudioControlChannelNameRight,
															   idupper | 1U, usage);
			if (!control) {
				errorMsg("error: createVolumeControl failed\n");
				goto Done;
			}
			control->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)volumeChangeHandler, this);
			this->addDefaultAudioControl(control);
			control->release();

			goto createMuteControl;
		}
		/*
		 * Some digital pin complexes have mute control
		 */
		if (haveDigitalMuteControl(initOssMask))
			goto createMuteControl;
		else
			goto createSelectorControl;
	}

	minMaxDb = getMinMaxDb(initOssMask);
	minDb = (IOFixed) (minMaxDb >> 32);
	maxDb = (IOFixed) (minMaxDb & ~0UL);

	if ((minDb == ~0L) || (maxDb == ~0L)) {
		//logMsg("warning: found invalid min/max dB (using default -22.5 -> 0.0dB range)\n"); //-22.5 -> 0.0
		minDb = static_cast<int>(static_cast<unsigned>(-22) << 16) + (65536 / 2);
		maxDb = 0 << 16;
	}
	
	/* Create Volume controls */
	/* Left channel */
	control = IOAudioLevelControl::createVolumeControl(mDevice->mMixerDefaults[initOssDev],
													   0,	
													   100,	
													   minDb,
													   maxDb,
													   kIOAudioControlChannelIDDefaultLeft,
													   kIOAudioControlChannelNameLeft,
													   idupper | 0U,
													   usage);
    if (!control) {
        errorMsg("error: createVolumeControl failed\n");
        goto Done;
    }
    
    control->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)volumeChangeHandler, this);
    this->addDefaultAudioControl(control);
    control->release();
    
	/* Right channel */
	control = IOAudioLevelControl::createVolumeControl(mDevice->mMixerDefaults[initOssDev],
													   0,	
													   100,	
													   minDb,
													   maxDb,
													   kIOAudioControlChannelIDDefaultRight,
													   kIOAudioControlChannelNameRight,
													   idupper | 1U,
													   usage);
    if (!control) {
        errorMsg("error: createVolumeControl failed\n");
        goto Done;
    }
    
    control->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)volumeChangeHandler, this);
    this->addDefaultAudioControl(control);
    control->release();
    
	// Create mute control
createMuteControl:
    control = IOAudioToggleControl::createMuteControl(false,	// initial state - unmuted
													  kIOAudioControlChannelIDAll,	// Affects all channels
													  kIOAudioControlChannelNameAll,
													  idupper | 2U,
													  usage);
    if (!control) {
		errorMsg("error: createMuteControl failed\n");
        goto Done;
    }
	
    control->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)muteChangeHandler, this);
    this->addDefaultAudioControl(control);
    control->release();

createSelectorControl:
	if(usage == kIOAudioControlUsageOutput) {
		mSelControl = IOAudioSelectorControl::createOutputSelector(mPortType,
																   kIOAudioControlChannelIDAll,
																   kIOAudioControlChannelNameAll,
																   idupper | 5U);
	}else{
		mSelControl = IOAudioSelectorControl::createInputSelector(mPortType,
																  kIOAudioControlChannelIDAll,
																  kIOAudioControlChannelNameAll,
																  idupper | 5U);
	}
	if(mSelControl != 0) {
		mSelControl->addAvailableSelection(mPortType, mPortName);
		mSelControl->setValueChangeHandler(SelectorChanged, this);
		this->addDefaultAudioControl(mSelControl);
	}
	
	result = true;

Done:
	return result;
}

__attribute__((visibility("hidden")))
void VoodooHDAEngine::setPinName(UInt32 pinConfig, const char* name)
{
	UInt32 previousPortType;
	if (!name)
		return;
	previousPortType = mPortType;
	mPortName = name;
	mPortType = pinConfigToSelection(pinConfig);
	beginConfigurationChange();
	setDescription(name);
	if(mSelControl == 0) {
		completeConfigurationChange();
		updateHarmanDspTarget();
		return;
	}
	
	mSelControl->removeAvailableSelection(previousPortType);
	mSelControl->addAvailableSelection(mPortType, name);
	mSelControl->setValue(mPortType);
	completeConfigurationChange();
	updateHarmanDspTarget();
}

void VoodooHDAEngine::setPinNameForDigital(const char* name, UInt32 portType, UInt32 mask)
{
	if (!(mask & 3U))
		return;
	if (!isRegistered) {
		if ((mask & 1U) && name) {
			if (name != &mPortNameBuf[0]) {
				strncpy(&mPortNameBuf[0], name, sizeof mPortNameBuf);
				mPortNameBuf[sizeof(mPortNameBuf) - 1] = '\0';
			}
			mPortName = &mPortNameBuf[0];
		}
		if (mask & 2U)
			mPortType = portType;
		return;
	}
	beginConfigurationChange();
	if ((mask & 1U) && name) {
		if (name != &mPortNameBuf[0]) {
			strncpy(&mPortNameBuf[0], name, sizeof mPortNameBuf);
			mPortNameBuf[sizeof(mPortNameBuf) - 1] = '\0';
		}
		mPortName = &mPortNameBuf[0];
		setDescription(mPortName);
	}
	if (mask & 2U) {
		UInt32 previousPortType = mPortType;
		mPortType = portType;
		if (mSelControl) {
			mSelControl->removeAvailableSelection(previousPortType);
			mSelControl->addAvailableSelection(mPortType, mPortName);
			mSelControl->setValue(mPortType);
		}
		if (mStream) {
			mStream->setTerminalType(selectionAndDirectionToTerminalType(mPortType, getEngineDirection()));
		}
	}
	completeConfigurationChange();
}

__attribute__((visibility("hidden")))
IOReturn VoodooHDAEngine::volumeChangeHandler(IOService *target, IOAudioControl *volumeControl, SInt32 oldValue, SInt32 newValue)
{
	IOReturn result = kIOReturnBadArgument;
	VoodooHDAEngine *audioEngine = OSDynamicCast(VoodooHDAEngine, target);

	if (audioEngine) {
		result = audioEngine->volumeChanged(volumeControl, oldValue, newValue);
	}

	return result;
}

__attribute__((visibility("hidden")))
IOReturn VoodooHDAEngine::volumeChanged(IOAudioControl *volumeControl, SInt32 oldValue, SInt32 newValue)
{
	if(mVerbose >2)
		errorMsg("VoodooHDAEngine[%p]::volumeChanged(%p, %ld, %ld)\n", this, volumeControl, (long int)oldValue, (long int)newValue);

	if (volumeControl) {
		if (mUseSoftVolume) {
			int v = static_cast<int>(newValue);
			if (v < 0) v = 0;
			if (v > 100) v = 100;
			UInt32 chId = volumeControl->getChannelID();
			if (chId == 1) {
				oldOutVolumeLeft = static_cast<UInt32>(v);
				mSoftGainL = kSoftVolGain[v];
			} else if (chId == 2) {
				oldOutVolumeRight = static_cast<UInt32>(v);
				mSoftGainR = kSoftVolGain[v];
			} else {
				oldOutVolumeLeft = oldOutVolumeRight = static_cast<UInt32>(v);
				mSoftGainL = mSoftGainR = kSoftVolGain[v];
			}
			return kIOReturnSuccess;
		}

		int ossDev = ( getEngineDirection() == kIOAudioStreamDirectionOutput) ? SOUND_MIXER_VOLUME:
		SOUND_MIXER_MIC;

		PcmDevice *pcmDevice = mChannel->pcmDevice;
		
		switch (ossDev) {
			case SOUND_MIXER_VOLUME:
				/* Left channel */
				if(volumeControl->getChannelID() == 1) {
					oldOutVolumeLeft = newValue;
					if (mEnableVolumeChangeFix) {
						mDevice->audioCtlOssMixerSet(pcmDevice, SOUND_MIXER_PCM, newValue, newValue);
					} else {
						mDevice->audioCtlOssMixerSet(pcmDevice, SOUND_MIXER_VOLUME, newValue, pcmDevice->right[0]);
					}
          
				}
				/* Right channel */
				else if(volumeControl->getChannelID() == 2) {
					oldOutVolumeRight = newValue;
					if (mEnableVolumeChangeFix) {
						mDevice->audioCtlOssMixerSet(pcmDevice, SOUND_MIXER_PCM, newValue, newValue);
					} else {
						mDevice->audioCtlOssMixerSet(pcmDevice, SOUND_MIXER_VOLUME, pcmDevice->left[0], newValue);
					}
				}
				
				break;
			case SOUND_MIXER_MIC:
				oldInputGain = newValue;
				mDevice->audioCtlOssMixerSet(pcmDevice, ossDev, newValue, newValue);
				break;
			default:
				break;
		}
		// cue8chalk: this seems to be needed when pin configs aren't set properly
		if (mEnableVolumeChangeFix) {
			for (int n = 0; n < SOUND_MIXER_NRDEVICES; n++){
				mDevice->audioCtlOssMixerSet(pcmDevice, n, newValue, newValue);
			}
		}
    
	}

	return kIOReturnSuccess;
}

__attribute__((visibility("hidden")))
IOReturn VoodooHDAEngine::muteChangeHandler(IOService *target, IOAudioControl *muteControl, SInt32 oldValue, SInt32 newValue)
{
	IOReturn result = kIOReturnBadArgument;
	VoodooHDAEngine *audioEngine = OSDynamicCast(VoodooHDAEngine, target);

	if (audioEngine) {
		result = audioEngine->muteChanged(muteControl, oldValue, newValue);
	}

	return result;
}

__attribute__((visibility("hidden")))
IOReturn VoodooHDAEngine::muteChanged(IOAudioControl *muteControl, SInt32 oldValue, SInt32 newValue)
{
	if(mVerbose >2)
		errorMsg("VoodooHDAEngine[%p]::outputMuteChanged(%p, %ld, %ld)\n", this, muteControl, (long int)oldValue, (long int)newValue);

	if (mUseSoftVolume) {
		mSoftMuted = (newValue != 0);
		return kIOReturnSuccess;
	}
    
	int ossDev = ( getEngineDirection() == kIOAudioStreamDirectionOutput) ? SOUND_MIXER_VOLUME:
																			SOUND_MIXER_MIC;
    
	PcmDevice *pcmDevice = mChannel->pcmDevice;
    
	if (newValue) {
        // VertexBZ: Mute fix
        if(mEnableMuteFix){
          mDevice->audioCtlOssMixerSet(pcmDevice, SOUND_MIXER_PCM, 0, 0);
        } else {
          mDevice->audioCtlOssMixerSet(pcmDevice, ossDev, 0, 0);
        }
	} else {
		if (mChannel->funcGroup->audio.assocs[mChannel->assocNum].digital) {
			oldOutVolumeLeft = oldOutVolumeRight = oldInputGain = 100;
		}

        // VertexBZ: Mute fix
        if(mEnableMuteFix){
            mDevice->audioCtlOssMixerSet(pcmDevice, SOUND_MIXER_PCM,
                                         (ossDev == SOUND_MIXER_VOLUME) ? oldOutVolumeLeft : oldInputGain,
                                         (ossDev == SOUND_MIXER_VOLUME) ? oldOutVolumeRight: oldInputGain);
        } else {
            
          mDevice->audioCtlOssMixerSet(pcmDevice, ossDev,
									   (ossDev == SOUND_MIXER_VOLUME) ? oldOutVolumeLeft : oldInputGain,
									   (ossDev == SOUND_MIXER_VOLUME) ? oldOutVolumeRight: oldInputGain);
		}
	}
    
    return kIOReturnSuccess;
}
	
OSString *VoodooHDAEngine::getLocalUniqueID()
{
	if (!mDevice || !mDevice->mPciNub)
			return super::getLocalUniqueID();
	
	OSString *ioName = OSDynamicCast(OSString, mDevice->mPciNub->getProperty("IOName"));
	if (!ioName)
			return super::getLocalUniqueID();
	
	char str[64] = "";
	snprintf(str, sizeof str, "%s:%lx", ioName->getCStringNoCopy(), (long unsigned int)index);
	return OSString::withCString(str);
}
