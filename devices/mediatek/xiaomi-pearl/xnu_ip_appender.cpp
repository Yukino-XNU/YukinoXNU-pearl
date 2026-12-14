/* SPDX-License-Identifier: MIT */
/*
 * Minimal diagnostic AppleIPAppender IOService + IOUserClient for iOS 16.7.16
 * CommCenter (ApplePDPHelperInterface).
 *
 * CommCenter's ApplePDPHelperInterface::init() matches IOServiceMatching("AppleIPAppender"),
 * opens it with type=0, and registers kIOGeneralInterest notification. Without this
 * service, init() fails and leaves a NULL singleton pointer that later SIGSEGVs in
 * ApplePDPHelperInterface::callStructMethod() when locking its mutex at offset 0.
 *
 * This service satisfies the open/interest lifecycle honestly, logs every selector
 * and input prefix invoked by CommCenter, and returns kIOReturnUnsupported for
 * unimplemented selectors (never synthesizing fake success).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

class AppleIPAppender : public IOService {
    OSDeclareDefaultStructors(AppleIPAppender);
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleIPAppender, IOService);

bool AppleIPAppender::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    setName("AppleIPAppender");
    setProperty(kIOUserClientClassKey, "AppleIPAppenderUserClient");
    setProperty("YukinoDiagnosticOnly", kOSBooleanTrue);
    registerService();
    IOLog("YukinoXNU: AppleIPAppender service published for CommCenter/ApplePDPHelper\n");
    return true;
}

class AppleIPAppenderUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleIPAppenderUserClient);
    uint32_t m_log_budget;
    char     m_client_name[32];
public:
    bool initWithTask(task_t task, void *security, UInt32 type,
                      OSDictionary *props) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient);

bool AppleIPAppenderUserClient::initWithTask(task_t task, void *security,
                                             UInt32 type, OSDictionary *props)
{
    if (type != 0 || !task || !IOUserClient::initWithTask(task, security, type, props))
        return false;
    m_log_budget = 64U;
    bzero(m_client_name, sizeof(m_client_name));
    proc_name(proc_selfpid(), m_client_name, (int)sizeof(m_client_name));
    IOLog("YukinoXNU: AppleIPAppender client open proc='%s' pid=%d type=%u\n",
          m_client_name, proc_selfpid(), (unsigned)type);
    return true;
}

IOReturn AppleIPAppenderUserClient::clientClose(void)
{
    IOLog("YukinoXNU: AppleIPAppender client close proc='%s'\n", m_client_name);
    terminate();
    return kIOReturnSuccess;
}

IOReturn AppleIPAppenderUserClient::externalMethod(uint32_t selector,
                                                   IOExternalMethodArguments *args,
                                                   __unused IOExternalMethodDispatch *dispatch,
                                                   __unused OSObject *target,
                                                   __unused void *reference)
{
    if (!args)
        return kIOReturnBadArgument;

    if (m_log_budget > 0U) {
        m_log_budget--;
        char hex[40];
        hex[0] = 0;
        uint32_t sin_sz = args->structureInputSize;
        if (args->structureInput && sin_sz > 0U) {
            const uint8_t *p = (const uint8_t *)args->structureInput;
            unsigned show = sin_sz < 16U ? sin_sz : 16U;
            unsigned pos = 0;
            for (unsigned i = 0; i < show && pos + 3U < sizeof(hex); ++i)
                pos += (unsigned)snprintf(hex + pos, sizeof(hex) - pos, "%02x", (unsigned)p[i]);
            hex[pos] = 0;
        }
        char sc_buf[140];
        sc_buf[0] = 0;
        if (args->scalarInput && args->scalarInputCount > 0U) {
            unsigned show_sc = args->scalarInputCount < 8U ? args->scalarInputCount : 8U;
            unsigned sp = 0;
            for (unsigned i = 0; i < show_sc && sp + 20U < sizeof(sc_buf); ++i)
                sp += (unsigned)snprintf(sc_buf + sp, sizeof(sc_buf) - sp, "%s0x%llx",
                                         i ? "," : "", (unsigned long long)args->scalarInput[i]);
            sc_buf[sp] = 0;
        }
        uint64_t in_desc_len  = args->structureInputDescriptor ?
                                args->structureInputDescriptor->getLength() : 0ULL;
        uint64_t out_desc_len = args->structureOutputDescriptor ?
                                args->structureOutputDescriptor->getLength() : 0ULL;
        IOLog("YukinoXNU: AppleIPAppender proc='%s' sel=%u sc_in=%u[%s] sc_out=%u "
              "st_in=%u(desc=%llu) st_out=%u(desc=%llu) hex=%s -> kIOReturnUnsupported\n",
              m_client_name, selector,
              args->scalarInputCount, sc_buf, args->scalarOutputCount,
              sin_sz, (unsigned long long)in_desc_len,
              args->structureOutputSize, (unsigned long long)out_desc_len,
              hex);
    }

    return kIOReturnUnsupported;
}

extern "C" void pearl_ip_appender_prepare(void)
{
    static AppleIPAppender *g_ip_appender;
    int ios = 0;
    if (g_ip_appender ||
        !PE_parse_boot_argn("yukino-ios-userland", &ios, sizeof(ios)) || ios != 1)
        return;

    IOService *parent = IOService::getServiceRoot();
    AppleIPAppender *svc = new AppleIPAppender;
    if (!parent || !svc) {
        if (svc) svc->release();
        return;
    }
    if (!svc->init() || !svc->attach(parent)) {
        svc->release();
        return;
    }
    if (!svc->start(parent)) {
        svc->detach(parent);
        svc->release();
        return;
    }
    g_ip_appender = svc;
}
