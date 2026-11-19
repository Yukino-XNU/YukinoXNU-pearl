/* SPDX-License-Identifier: MIT */
/* Register the immutable preinstalled diagnostic app without writing APFS Root. */
#pragma once
static int pearl_register_preinstalled_gpu(id workspace, Class proxyClass, SEL lookup)
{
    static const unsigned char info_hash[32]={0x87,0xf7,0x23,0xe1,0xbb,0x38,0xe4,0x09,0x5e,0x3e,0x78,0xe7,0xae,0x53,0x3d,0x2d,0x1a,0x36,0xc7,0xa8,0xdb,0x05,0xcb,0x34,0x99,0x41,0xc3,0x17,0x0d,0x0c,0x94,0x1b};
    static const unsigned char exe_hash[32]={0x7b,0x7c,0x11,0xd3,0x68,0x6a,0x24,0xd6,0x2a,0x64,0x61,0x8d,0xbb,0x1f,0x9f,0x6f,0x58,0xb8,0xbd,0x77,0x4e,0x72,0x6b,0xa7,0x08,0x1f,0xb6,0x87,0x18,0xf5,0x2c,0x60};
    static const unsigned char record_hash[32]={0x27,0x42,0x74,0x14,0x77,0x06,0xfb,0xe0,0x44,0x5e,0x60,0x97,0xa1,0x05,0xd1,0x89,0xb9,0xb1,0x2e,0xf7,0x03,0x15,0x4d,0xf2,0x83,0xed,0xe2,0x87,0x4c,0xa8,0xf9,0x16};
    char why[192]={0};
    int bundle=absolute_directory("/Applications/PearlGPUTest.app",why,sizeof why);
    if(bundle<0) { say("Pearl GPU existing: bundle unavailable %s",why); return -1; }
    int info=pearl_sa_file(bundle,"Info.plist",0,962,info_hash,0,why,sizeof why);
    if(info<0) { close(bundle);say("Pearl GPU existing: Info verification %s",why);return -1; }
    close(info);
    int executable=pearl_sa_file(bundle,"gpu-test",0,130880,exe_hash,1,why,sizeof why);
    close(bundle);
    if(executable<0) { say("Pearl GPU existing: executable verification %s",why);return -1; }
    close(executable);
    int folder=absolute_directory("/usr/share/pearl",why,sizeof why);
    int fd=folder<0 ? -1 : pearl_sa_file(folder,"gpu-app-registration.plist",0,1171,record_hash,0,why,sizeof why);
    if(folder>=0)close(folder);
    if(fd<0) { say("Pearl GPU existing: registration record verification %s",why);return -1; }
    NSDictionary *record=plist_from_fd(fd,1171);close(fd);
    if(![record[@"CFBundleIdentifier"] isEqual:@"org.pearl.GPUTest"] ||
       ![record[@"Path"] isEqual:@"/Applications/PearlGPUTest.app"]) return -1;
    SEL registration=sel_registerName("registerApplicationDictionary:");
    if(![workspace respondsToSelector:registration]) return -1;
    BOOL accepted=((BOOL(*)(id,SEL,id))objc_msgSend)(workspace,registration,record);
    for(unsigned poll=0;poll<12;++poll) {
        id proxy=((id(*)(id,SEL,id))objc_msgSend)(proxyClass,lookup,@"org.pearl.GPUTest");
        struct proxy_state state=proxy_state(proxy);
        NSString *path=canonical_path(object_value(proxy,"bundleURL"));
        BOOL verified=state.installed_known && state.installed &&
            state.placeholder_known && !state.placeholder &&
            [path isEqual:@"/Applications/PearlGPUTest.app"];
        say("Pearl GPU existing: accepted=%d poll=%u installed=%d/%d placeholder=%d/%d verified=%d path=%s",
            accepted,poll,state.installed_known,state.installed,state.placeholder_known,state.placeholder,
            verified,path.fileSystemRepresentation ?: "(none)");
        if(verified)return 0;
        usleep(250000);
    }
    return -1;
}
