/*
 * appreg: puts the applications of the small image, /hakios/Applications/NAME.app, on the Home Screen (etc/rc.jobs starts it
 * once a boot). There is no installd job here for it: each is copied into a bundle container of its own,
 * /var/containers/Bundle/Application/UUID, and told to LaunchServices as an installed one. How that is asked of iOS 27 (the
 * dictionary's keys, which of LSApplicationWorkspace's calls answers) is ios-hyper's, components/installer/installerd.m.
 * The UUID is made from the bundle's identifier, so that it is the same at every boot.
 *
 * /var is made anew each time the phone starts, and so is LaunchServices' database: it waits for SpringBoard, then asks until
 * the answer is yes, for two minutes at most. Lines: "appreg: ...".
 */
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#define FROM    @"/hakios/Applications"
#define TO      @"/var/containers/Bundle/Application"

@interface NSObject (Appreg)
+ (id)defaultWorkspace;
+ (id)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)error;
- (NSURL *)url;
@end

extern int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int size);
extern int proc_name(int pid, void *buffer, uint32_t size);

static void
say(NSString *format, ...)
{
	va_list ap;

	va_start(ap, format);
	fprintf(stderr, "appreg: %s\n", [[NSString alloc] initWithFormat:format arguments:ap].UTF8String);
	va_end(ap);
}

static BOOL
running(const char *wanted)
{
	static pid_t pids[4096];
	int n = proc_listpids(1 /* PROC_ALL_PIDS */, 0, pids, sizeof(pids)) / (int)sizeof(pids[0]);
	char name[64];

	for (int i = 0; i < n; i++) {
		if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0 && strcmp(name, wanted) == 0) {
			return YES;
		}
	}
	return NO;
}

static NSString *
uuid_of(NSString *identifier)
{
	unsigned char h[CC_SHA256_DIGEST_LENGTH];

	CC_SHA256(identifier.UTF8String, (CC_LONG)strlen(identifier.UTF8String), h);
	return [[NSUUID alloc] initWithUUIDBytes:h].UUIDString;
}

static BOOL
put_in_place(NSString *from, NSString *container, NSString *identifier, NSString **to)
{
	NSFileManager *files = NSFileManager.defaultManager;
	NSError *error = nil;

	*to = [container stringByAppendingPathComponent:from.lastPathComponent];
	[files removeItemAtPath:*to error:nil];
	if (![files createDirectoryAtPath:container withIntermediateDirectories:YES attributes:@{ NSFilePosixPermissions: @0755 } error:&error] ||
	    ![files copyItemAtPath:from toPath:*to error:&error]) {
		say(@"%@ is not copied: %@", from, error);
		return NO;
	}
	[@{ @"MCMMetadataIdentifier": identifier, @"MCMMetadataContentClass": @1, @"MCMMetadataUUID": container.lastPathComponent,
	    @"MCMMetadataSchemaVersion": @1, @"MCMMetadataVersion": @5 }
	    writeToFile:[container stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"] atomically:YES];
	lchown(container.fileSystemRepresentation, 33, 33);             /* _installd's, as every installed application */
	for (NSString *name in [files enumeratorAtPath:container]) {
		lchown([container stringByAppendingPathComponent:name].fileSystemRepresentation, 33, 33);
	}
	return YES;
}

static NSString *
data_container(NSString *identifier)
{
	Class class = NSClassFromString(@"MCMAppDataContainer");
	NSError *error = nil;
	BOOL existed = NO;
	id made = [class containerWithIdentifier:identifier createIfNecessary:YES existed:&existed error:&error];

	if (made == nil) {
		say(@"%@: no data container: %@", identifier, class == Nil ? @"no MCMAppDataContainer" : error.description);
	}
	return [made url].path;
}

static NSString *
register_application(NSString *path, NSString *identifier)
{
	NSString *data = data_container(identifier);
	NSMutableDictionary *d = [@{
		@"ApplicationType": @"User", @"CFBundleIdentifier": identifier, @"CodeInfoIdentifier": identifier, @"CompatibilityState": @0,
		@"Entitlements": @{}, @"IsContainerized": @(data != nil), @"Path": path, @"BundleContainer": path.stringByDeletingLastPathComponent,
		@"SignerOrganization": @"Apple Inc.", @"SignatureVersion": @132352, @"SignerIdentity": @"Apple iPhone OS Application Signing",
		@"IsAdHocSigned": @YES, @"LSInstallType": @1, @"HasMIDBasedSINF": @0, @"MissingSINF": @0, @"FamilyID": @0,
		@"IsOnDemandInstallCapable": @0, @"IsDeletable": @YES,
	} mutableCopy];
	id workspace = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
	SEL installed = NSSelectorFromString(@"registerContainerizedApplicationWithInfoDictionaries:operationUUID:requestContext:saveObserver:registrationError:");
	SEL rebuilt = NSSelectorFromString(@"registerApplicationForRebuildWithInfoDictionaries:requestContext:registrationError:");
	NSError *first = nil, *second = nil;

	if (data != nil) {
		d[@"Container"] = data;
		d[@"EnvironmentVariables"] = @{ @"CFFIXED_USER_HOME": data, @"HOME": data, @"TMPDIR": [data stringByAppendingPathComponent:@"tmp"] };
	}
	/* (each answer is a word that need not be 0 or 1) */
	if ([workspace respondsToSelector:installed]) {
		uintptr_t yes = ((uintptr_t (*)(id, SEL, id, id, id, id, NSError **))objc_msgSend)(workspace, installed, @[ d ], [NSUUID UUID], nil, nil, &first);

		if (yes != 0 && first == nil) {
			return nil;
		}
	}
	if ([workspace respondsToSelector:rebuilt]) {
		uintptr_t yes = ((uintptr_t (*)(id, SEL, id, id, NSError **))objc_msgSend)(workspace, rebuilt, @[ d ], nil, &second);

		if (yes != 0 && second == nil) {
			return nil;
		}
	}
	return workspace == nil ? @"no LSApplicationWorkspace" : [NSString stringWithFormat:@"%@; %@", first, second];
}

int
main(void)
{
	@autoreleasepool {
		NSFileManager *files = NSFileManager.defaultManager;
		NSMutableDictionary<NSString *, NSString *> *left = [NSMutableDictionary dictionary];
		NSDate *start = [NSDate date];

		signal(SIGHUP, SIG_IGN);
		for (NSString *name in [files contentsOfDirectoryAtPath:FROM error:nil]) {
			NSString *from = [FROM stringByAppendingPathComponent:name], *to = nil;
			NSString *identifier = [NSDictionary dictionaryWithContentsOfFile:[from stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];

			if ([name hasSuffix:@".app"] && identifier != nil &&
			    put_in_place(from, [TO stringByAppendingPathComponent:uuid_of(identifier)], identifier, &to)) {
				left[identifier] = to;
			}
		}
		say(@"%lu applications in place", (unsigned long)left.count);
		dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
		dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
		while (!running("SpringBoard") && -start.timeIntervalSinceNow < 120) {
			sleep(1);
		}
		sleep(6);                       /* (LaunchServices reads the system's own applications in first) */
		for (unsigned round = 0; left.count > 0 && round < 12; round++) {
			for (NSString *identifier in left.allKeys) {
				NSString *why = register_application(left[identifier], identifier);

				if (why == nil) {
					say(@"%@ is on the Home Screen, %.0f s after this began", identifier, -start.timeIntervalSinceNow);
					[left removeObjectForKey:identifier];
				} else if (round == 0 || round == 11) {
					say(@"%@ was refused by LaunchServices: %@", identifier, why);
				}
			}
			if (left.count > 0) {
				sleep(5);
			}
		}
		return left.count > 0;
	}
}
