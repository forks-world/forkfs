#import "RevisionVolume.h"
#import "RevisionConfig.h"
#import <CommonCrypto/CommonDigest.h>
#include "rpc.h"
#include "filesystem_limits.h"
#include <bit>
#include <memory>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <stdlib.h>

namespace {
void require(bool ok,int code,const char* message){if(!ok)throw forkfs::RpcError(code,message);}
NSString* requiredFilename(FSFileName* name){NSString* value=name.string;require(value!=nil,EINVAL,"invalid UTF-8 name");return value;}
forkfs::String bytes(NSString* value){NSData* data=[value dataUsingEncoding:NSUTF8StringEncoding];require(data!=nil,EINVAL,"invalid UTF-8 argument");return forkfs::String(data.length?static_cast<const char*>(data.bytes):"",data.length);}
NSDictionary* object(const forkfs::String& value){
    NSData* data=[NSData dataWithBytes:value.data() length:value.size()];
    id result=[NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    require([result isKindOfClass:NSDictionary.class],EPROTO,"invalid daemon JSON");return result;
}
forkfs::String hexDecode(NSString* hex){
    require([hex isKindOfClass:NSString.class] && (hex.length%2)==0,EPROTO,"invalid hex payload");
    auto raw=bytes(hex);
    auto nibble=[](char c)->int{if(c>='0' && c<='9')return c-'0';if(c>='a' && c<='f')return c-'a'+10;if(c>='A' && c<='F')return c-'A'+10;return -1;};
    forkfs::String out;out.reserve(raw.size()/2);
    for(size_t i=0;i<raw.size();i+=2){
        int hi=nibble(raw[i]),lo=nibble(raw[i+1]);
        require(hi>=0 && lo>=0,EPROTO,"invalid hex character");
        out.push_back(static_cast<char>((hi<<4)|lo));
    }
    return out;
}
NSError* posix(int code){return fs_errorForPOSIXError(code);}
FSItemType itemType(NSDictionary* a){return [a[@"directory"] boolValue]?FSItemTypeDirectory:[a[@"fifo"] boolValue]?FSItemTypeFIFO:[a[@"socket"] boolValue]?FSItemTypeSocket:[a[@"symlink"] boolValue]?FSItemTypeSymlink:FSItemTypeFile;}
NSString* timestamp(timespec t) {
    require(t.tv_sec>=0 && t.tv_nsec>=0 && t.tv_nsec<1000000000 &&
        uint64_t(t.tv_sec)<=(uint64_t(INT64_MAX)-uint64_t(t.tv_nsec))/1000000000,EINVAL,"invalid inode time");
    return [@(uint64_t(t.tv_sec)*1000000000+uint64_t(t.tv_nsec)) stringValue];
}
BOOL emitsDotEntriesWithoutAttributes(void) {
    char release[64]={0};size_t length=sizeof release-1;long major=27;
    if(sysctlbyname("kern.osrelease",release,&length,nullptr,0)==0)major=strtol(release,nullptr,10);
    return major>=27;
}
}
@interface RevisionItem : FSItem
@property NSString* inode;
@property uint64_t number;
@property uint64_t parent;
@property NSDictionary* attrs;
@property NSString* reader;
@property NSString* writer;
@property BOOL detached;
@end
@implementation RevisionItem
@end

@implementation RevisionVolumeBase {
@protected
    NSRecursiveLock* _lock;
    NSMutableDictionary<NSString*,RevisionItem*>* _items;
    NSMutableDictionary<NSString*,NSNumber*>* _numbers;
    NSMutableDictionary<NSNumber*,NSMutableDictionary*>* _streams;
    uint64_t _nextItem,_nextStream;
    forkfs::String _socket;
    forkfs::LoopbackEndpoint _loopback;
    std::unique_ptr<forkfs::RpcConnection> _rpc;
    BOOL _bridged;
    NSString* _session;
    NSString* _view;
    BOOL _revision,_readOnly,_alive,_scoped,_initialized;
    NSURL* _runtime;
    uid_t _uid;gid_t _gid;
    RevisionItem* _root;
    dispatch_source_t _heartbeat;
}

- (forkfs::String)rawRequest:(const std::vector<forkfs::String>&)fields {
    require(_rpc!=nullptr,ESTALE,"mount connection is closed");
    return _rpc->request(fields);
}
- (forkfs::String)call:(NSArray<NSString*>*)args {
    require(_alive,ESTALE,"mount session is closed");std::vector<forkfs::String> fields;
    fields.reserve(args.count+4);
    for(NSString* arg in args)fields.push_back(bytes(arg));
    fields.push_back(_revision?"--revision":"--world");fields.push_back(bytes(_view));
    fields.push_back("--session");fields.push_back(bytes(_session));
    return [self rawRequest:fields];
}
- (NSDictionary*)json:(NSArray<NSString*>*)args {return object([self call:args]);}
- (NSError*)perform:(void(^)(void))operation {
    [_lock lock];NSError* error=nil;
    @try {try{require(!_initialized || _alive,ESTALE,"mount session is closed");operation();}catch(const forkfs::RpcError& e){error=posix(e.code);}
          catch(const std::exception& e){error=posix(forkfs::rpc_posix_error(e.what()));}}
    @catch(NSException* e){error=posix(EIO);}
    @finally{[_lock unlock];}
    return error;
}
- (uint64_t)numberForInode:(NSString*)inode {
    require([inode isKindOfClass:NSString.class] && inode.length==32,EPROTO,"invalid inode attributes");
    NSNumber* number=_numbers[inode];if(!number){number=@(_nextItem++);_numbers[inode]=number;}return number.unsignedLongLongValue;
}
- (RevisionItem*)remember:(NSDictionary*)attrs parent:(uint64_t)parent {
    require([attrs isKindOfClass:NSDictionary.class],EPROTO,"invalid inode attributes");
    NSString* inode=attrs[@"inode_id"];require([inode isKindOfClass:NSString.class] && inode.length==32,EPROTO,"invalid inode attributes");
    RevisionItem* item=_items[inode];if(!item){item=[RevisionItem new];item.inode=inode;item.number=[self numberForInode:inode];_items[inode]=item;}
    item.attrs=attrs;item.parent=parent;return item;
}
- (FSItemAttributes*)attributes:(RevisionItem*)item {
    NSDictionary* a=item.attrs;FSItemAttributes* r=[FSItemAttributes new];r.type=itemType(a);
    r.fileID=(FSItemID)item.number;r.parentID=(FSItemID)item.parent;r.mode=item==_root?0700:[a[@"mode"] unsignedIntValue];r.linkCount=[a[@"links"] unsignedLongLongValue];
    r.uid=_uid;r.gid=_gid;r.flags=[a[@"flags"] unsignedIntValue];r.size=[a[@"size"] unsignedLongLongValue];
    r.allocSize=a[@"allocated_size"]?[a[@"allocated_size"] unsignedLongLongValue]:r.size;
    uint64_t m=[a[@"modified_ns"] unsignedLongLongValue],c=[a[@"changed_ns"] unsignedLongLongValue];
    r.modifyTime=(timespec){(time_t)(m/1000000000),(long)(m%1000000000)};
    r.changeTime=(timespec){(time_t)(c/1000000000),(long)(c%1000000000)};
    uint64_t at=[a[@"accessed_ns"] unsignedLongLongValue],birth=[a[@"birth_ns"] unsignedLongLongValue];
    r.accessTime=(timespec){(time_t)(at/1000000000),(long)(at%1000000000)};
    r.birthTime=(timespec){(time_t)(birth/1000000000),(long)(birth%1000000000)};
    r.supportsLimitedXAttrs=YES;r.inhibitKernelOffloadedIO=YES;return r;
}
- (RevisionItem*)item:(FSItem*)item {
    require([item isKindOfClass:RevisionItem.class],EINVAL,"invalid mount item");
    RevisionItem* result=(RevisionItem*)item;require(_items[result.inode]==result,ESTALE,"item belongs to another volume");return result;
}
- (NSString*)handle:(RevisionItem*)item {return item.writer?:item.reader;}
- (void)refresh:(RevisionItem*)item {
    if([item.attrs[@"links"] unsignedLongLongValue]==0 && ![self handle:item])return;
    NSString* handle=[self handle:item];item.attrs=[self json:handle?@[@"fs-hstat",handle]:@[@"inode-stat",item.inode]];
}
- (void)writable {require(!_readOnly,EROFS,"revision mount is read-only");}

- (instancetype)initWithRuntimeURL:(NSURL*)url error:(NSError**)error {return [self initWithRuntimeURL:url readOnly:NO error:error];}
- (instancetype)initWithRuntimeURL:(NSURL*)url readOnly:(BOOL)readOnly error:(NSError**)error {
    BOOL scoped=[url startAccessingSecurityScopedResource];
    NSDictionary* loaded=RevisionLoadDescriptor(url,error);if(!loaded){if(scoped)[url stopAccessingSecurityScopedResource];return nil;}
    if(!(self=[super initWithVolumeID:[[FSVolumeIdentifier alloc] initWithUUID:RevisionDescriptorUUID(loaded)] volumeName:[FSFileName nameWithString:@"ForkFS"]])){if(scoped)[url stopAccessingSecurityScopedResource];return nil;}
    _lock=[NSRecursiveLock new];_items=[NSMutableDictionary new];_numbers=[NSMutableDictionary new];_streams=[NSMutableDictionary new];_nextItem=3;_nextStream=1;
    _runtime=url;_scoped=scoped;
    NSError* failure=[self perform:^{
        NSDictionary* config=loaded;
        BOOL revision=config[@"revision"]!=nil;id view=config[revision?@"revision":@"world"];
        require([view isKindOfClass:NSString.class] && (config[@"world"]==nil || config[@"revision"]==nil),EINVAL,"select exactly one view");
        _view=view;_revision=revision;_readOnly=readOnly||revision;_socket=bytes([url.path stringByAppendingPathComponent:@"control.sock"]);
        if(config[@"rpc"]){_bridged=YES;_loopback.port=[config[@"rpc"][@"port"] unsignedShortValue];_loopback.key=bytes(config[@"rpc"][@"key"]);}
        _rpc=std::make_unique<forkfs::RpcConnection>(_socket,_bridged?std::optional<forkfs::LoopbackEndpoint>(_loopback):std::nullopt);
        auto session=object([self rawRequest:{"session-open","60000"}]);_session=session[@"session"];
        require([_session isKindOfClass:NSString.class],EPROTO,"invalid session response");_alive=YES;
        NSDictionary* root=[self json:@[@"inode-root"]];require([root[@"repository"] isEqual:config[@"repository"]],ESTALE,"repository identity changed");
        NSDictionary* label=[self json:@[@"fs-volume-name"]];require([label[@"name"] isKindOfClass:NSString.class],EPROTO,"invalid volume name response");self.name=[FSFileName nameWithString:label[@"name"]];
        _uid=[root[@"uid"] unsignedIntValue];_gid=[root[@"gid"] unsignedIntValue];
        _root=[self remember:root[@"inode"] parent:FSItemIDParentOfRoot];_root.number=FSItemIDRootDirectory;_numbers[_root.inode]=@(FSItemIDRootDirectory);
    }];
    if(failure){[self shutdown];if(error)*error=failure;return nil;}
    _initialized=YES;
    __weak RevisionVolumeBase* weak=self;
    _heartbeat=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
    dispatch_source_set_timer(_heartbeat,dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC),15*NSEC_PER_SEC,NSEC_PER_SEC);
    dispatch_source_set_event_handler(_heartbeat,^{RevisionVolumeBase* volume=weak;if(!volume)return;
        NSError* failure=[volume perform:^{require(volume->_alive,ESTALE,"closed mount");[volume rawRequest:{"session-keepalive",bytes(volume->_session)}];}];
        if(failure){[volume->_lock lock];volume->_alive=NO;[volume->_lock unlock];}
    });dispatch_resume(_heartbeat);return self;
}
- (void)shutdown {
    [_lock lock];if(_heartbeat){dispatch_source_cancel(_heartbeat);_heartbeat=nil;}
    if(_session && _rpc){try{[self rawRequest:{"session-close",bytes(_session)}];}catch(...){} _session=nil;}
    if(_rpc){_rpc->close();_rpc.reset();}
    _alive=NO;[_streams removeAllObjects];[_items removeAllObjects];[_lock unlock];
}
- (void)dealloc {[self shutdown];if(_scoped)[_runtime stopAccessingSecurityScopedResource];}
- (FSItem*)testingRootItem { [_lock lock]; FSItem* r=_root; [_lock unlock]; return r; }
- (FSItem*)testingItemForInode:(NSString*)inode { [_lock lock]; FSItem* it=_items[inode]; [_lock unlock]; return it; }

#pragma mark - FSVolumePathConfOperations & FSVolumeCommonOperations

- (NSInteger)maximumLinkCount{return forkfs::maximum_link_count;}
- (NSInteger)maximumNameLength{return 255;}
- (BOOL)restrictsOwnershipChanges{return YES;}
- (BOOL)truncatesLongNames{return NO;}
// The inclusive native bound is representable in 18 bits.
- (NSInteger)maximumXattrSizeInBits{return std::bit_width(forkfs::maximum_xattr_bytes);}
- (uint64_t)maximumFileSize{return forkfs::maximum_file_bytes;}
#ifdef FSKIT_API_AVAILABILITY_V2_4
- (FSMountOptions)requestedMountOptions {return _readOnly?FSMountOptionsReadOnly:0;}
#endif
- (FSVolumeSupportedCapabilities*)supportedVolumeCapabilities {
    FSVolumeSupportedCapabilities* c=[FSVolumeSupportedCapabilities new];c.supportsHardLinks=YES;c.supportsSymbolicLinks=YES;
    c.supportsPersistentObjectIDs=NO;c.supports64BitObjectIDs=YES;c.supportsSparseFiles=YES;c.supports2TBFiles=NO;
    c.caseFormat=FSVolumeCaseFormatSensitive;return c;
}
- (FSStatFSResult*)volumeStatistics {
    FSStatFSResult* r=[[FSStatFSResult alloc] initWithFileSystemTypeName:@"forkfs"];
    (void)[self perform:^{NSDictionary* space=[self json:@[@"inode-space"]];uint64_t block=[space[@"block_size"] unsignedLongLongValue];
        r.blockSize=block;r.ioSize=256*1024;r.totalBlocks=[space[@"blocks"] unsignedLongLongValue];
        r.freeBlocks=[space[@"free_blocks"] unsignedLongLongValue];r.availableBlocks=[space[@"available_blocks"] unsignedLongLongValue];
        r.usedBlocks=r.totalBlocks-r.freeBlocks;r.totalBytes=r.totalBlocks*block;r.freeBytes=r.freeBlocks*block;
        r.availableBytes=r.availableBlocks*block;r.usedBytes=r.usedBlocks*block;r.totalFiles=[space[@"files"] unsignedLongLongValue];r.freeFiles=[space[@"free_files"] unsignedLongLongValue];
    }];return r;
}
- (void)mountWithOptions:(FSTaskOptions*)options replyHandler:(void(^)(NSError*))reply {
    [_lock lock];if([options.taskOptions containsObject:@"ro"] || [options.taskOptions containsObject:@"rdonly"])_readOnly=YES;[_lock unlock];reply(nil);
}
- (void)unmountWithReplyHandler:(void(^)(void))reply {[self shutdown];reply();}
- (void)synchronizeWithFlags:(FSSyncFlags)flags replyHandler:(void(^)(NSError*))reply {reply([self perform:^{[self json:@[@"inode-sync"]];}]);}
- (void)reclaimItem:(FSItem*)item replyHandler:(void(^)(NSError*))reply {
    NSError* e=[self perform:^{auto it=[self item:item];require(!it.reader && !it.writer,EBUSY,"reclaim of open inode");
        if(it!=_root)[_items removeObjectForKey:it.inode]; // numbers remain stable for the mount lifetime
    }];reply(e);
}
- (BOOL)isVolumeRenameInhibited{return NO;}
- (BOOL)isOpenCloseInhibited{return NO;}

#pragma mark - Shared Operation Implementations (single-RPC compound paths)

- (FSFileName*)coreSetVolumeName:(FSFileName*)name {
    [self writable];require(name.string!=nil,EINVAL,"invalid UTF-8 volume name");
    NSDictionary* label=[self json:@[@"fs-set-volume-name",name.string]];
    require([label[@"name"] isEqual:name.string],EPROTO,"volume rename response mismatch");
    FSFileName* result=[FSFileName nameWithString:label[@"name"]];self.name=result;return result;
}
- (FSItemAttributes*)coreSetAttributes:(FSItemSetAttributesRequest*)request onItem:(FSItem*)item {
    [self writable];RevisionItem* it=[self item:item];
    require((itemType(it.attrs)!=FSItemTypeFIFO && itemType(it.attrs)!=FSItemTypeSocket) || ![request isValid:FSItemAttributeSize],EINVAL,"special inode size is fixed at zero");
    require(it!=_root || ![request isValid:FSItemAttributeMode] || request.mode==0700,EPERM,"mount root must remain private");
    NSString* mode=[request isValid:FSItemAttributeMode]?[@(request.mode) stringValue]:@"-";
    NSString* size=[request isValid:FSItemAttributeSize]?[@(request.size) stringValue]:@"-";
    NSString* mtime=[request isValid:FSItemAttributeModifyTime]?timestamp(request.modifyTime):@"-";
    NSString* atime=[request isValid:FSItemAttributeAccessTime]?timestamp(request.accessTime):@"-";
    NSString* birth=[request isValid:FSItemAttributeBirthTime]?timestamp(request.birthTime):@"-";
    // Only these attributes are persisted by the current inode schema.
    require((![request isValid:FSItemAttributeUID] || request.uid==_uid) && (![request isValid:FSItemAttributeGID] || request.gid==_gid),EPERM,"ownership changes are unsupported");
    require(![request isValid:FSItemAttributeType] && ![request isValid:FSItemAttributeLinkCount] && ![request isValid:FSItemAttributeAllocSize] && ![request isValid:FSItemAttributeFileID] && ![request isValid:FSItemAttributeParentID] && ![request isValid:FSItemAttributeChangeTime] && ![request isValid:FSItemAttributeBackupTime] && ![request isValid:FSItemAttributeAddedTime],ENOTSUP,"unsupported inode attributes");
    require(![request isValid:FSItemAttributeFlags] || !(request.flags&~forkfs::supported_file_flags),ENOTSUP,"unsupported file flags");
    NSString* handle=[request isValid:FSItemAttributeSize]?(it.writer?:((itemType(it.attrs)==FSItemTypeDirectory)?([self handle:it]?:@"-"):@"-")):([self handle:it]?:@"-");
    if([request isValid:FSItemAttributeFlags])it.attrs=[self json:@[@"inode-setattr-flags",it.inode,mode,size,mtime,atime,birth,[@(request.flags) stringValue],handle]];
    else it.attrs=[self json:@[@"inode-setattr-times",it.inode,mode,size,mtime,atime,birth,handle]];
    request.consumedAttributes=([request isValid:FSItemAttributeFlags]?FSItemAttributeFlags:0)|([request isValid:FSItemAttributeUID]?FSItemAttributeUID:0)|([request isValid:FSItemAttributeGID]?FSItemAttributeGID:0)|([request isValid:FSItemAttributeMode]?FSItemAttributeMode:0)|([request isValid:FSItemAttributeSize]?FSItemAttributeSize:0)|([request isValid:FSItemAttributeModifyTime]?FSItemAttributeModifyTime:0)|([request isValid:FSItemAttributeAccessTime]?FSItemAttributeAccessTime:0)|([request isValid:FSItemAttributeBirthTime]?FSItemAttributeBirthTime:0);
    return [self attributes:it];
}
- (RevisionItem*)coreLookup:(FSFileName*)name inDirectory:(FSItem*)directory {
    auto dir=[self item:directory];NSString* filename=requiredFilename(name);require(!dir.detached,ENOENT,"directory is detached");
    return [self remember:[self json:@[@"inode-lookup",dir.inode,filename]] parent:dir.number];
}
- (RevisionItem*)coreCreateItemNamed:(FSFileName*)name type:(FSItemType)type inDirectory:(FSItem*)directory
                          attributes:(FSItemSetAttributesRequest*)request
                         parentAttrs:(FSItemAttributes**)parentAttrs {
    [self writable];auto dir=[self item:directory];
    auto mode=[request isValid:FSItemAttributeMode]?request.mode:(type==FSItemTypeDirectory?0755:type==FSItemTypeSocket?0777:0644);
    require(mode<=forkfs::supported_mode_bits,ENOTSUP,"unsupported creation mode");
    require(type==FSItemTypeDirectory || type==FSItemTypeFIFO || type==FSItemTypeSocket || type==FSItemTypeFile,ENOTSUP,"unsupported creation type");
    NSString* filename=requiredFilename(name);
    NSDictionary* reply;
    if(type==FSItemTypeDirectory){
        NSString* handle=dir.detached?[self handle:dir]:nil;
        reply=[self json:@[handle?@"fs-hmkdir-attrs":@"inode-mkdir-attrs",handle?:dir.inode,filename,[@(mode) stringValue]]];
    } else if(type==FSItemTypeFIFO) {
        reply=[self json:@[@"inode-mkfifo-attrs",dir.inode,filename,[@(mode) stringValue]]];
    } else if(type==FSItemTypeSocket) {
        reply=[self json:@[@"inode-mksocket-attrs",dir.inode,filename,[@(mode) stringValue]]];
    } else {
        reply=[self json:@[@"inode-create-file",dir.inode,filename,[@(mode) stringValue]]];
    }
    NSDictionary* attrs=reply[@"inode"];NSDictionary* parent=reply[@"parent"];
    require([attrs isKindOfClass:NSDictionary.class] && [parent isKindOfClass:NSDictionary.class],EPROTO,"invalid create response");
    dir.attrs=parent;
    if(parentAttrs)*parentAttrs=[self attributes:dir];
    RevisionItem* result=[self remember:attrs parent:dir.number];
    request.consumedAttributes=[request isValid:FSItemAttributeMode]?FSItemAttributeMode:0;
    return result;
}
- (RevisionItem*)coreCreateSymlinkNamed:(FSFileName*)name inDirectory:(FSItem*)directory
                             attributes:(FSItemSetAttributesRequest*)request
                           linkContents:(FSFileName*)contents
                            parentAttrs:(FSItemAttributes**)parentAttrs {
    [self writable];auto dir=[self item:directory];
    NSString* filename=requiredFilename(name);NSString* target=requiredFilename(contents);
    NSDictionary* reply=[self json:@[@"inode-symlink-attrs",dir.inode,filename,target]];
    NSDictionary* attrs=reply[@"inode"];NSDictionary* parent=reply[@"parent"];
    require([attrs isKindOfClass:NSDictionary.class] && [parent isKindOfClass:NSDictionary.class],EPROTO,"invalid symlink response");
    dir.attrs=parent;
    if(parentAttrs)*parentAttrs=[self attributes:dir];
    RevisionItem* result=[self remember:attrs parent:dir.number];
    request.consumedAttributes=0;
    return result;
}
- (void)coreCreateLinkToItem:(FSItem*)item named:(FSFileName*)name inDirectory:(FSItem*)directory
                   linkAttrs:(FSItemAttributes**)linkAttrs parentAttrs:(FSItemAttributes**)parentAttrs {
    [self writable];auto it=[self item:item],dir=[self item:directory];NSString* filename=requiredFilename(name);
    NSDictionary* reply=[self json:@[@"inode-link-attrs",it.inode,dir.inode,filename]];
    NSDictionary* attrs=reply[@"inode"];NSDictionary* parent=reply[@"parent"];
    require([attrs isKindOfClass:NSDictionary.class] && [parent isKindOfClass:NSDictionary.class],EPROTO,"invalid link response");
    it.attrs=attrs;dir.attrs=parent;
    if(linkAttrs)*linkAttrs=[self attributes:it];
    if(parentAttrs)*parentAttrs=[self attributes:dir];
}
- (void)coreRemoveItem:(FSItem*)item named:(FSFileName*)name fromDirectory:(FSItem*)directory
             itemAttrs:(FSItemAttributes**)itemAttrs parentAttrs:(FSItemAttributes**)parentAttrs {
    [self writable];auto it=[self item:item],dir=[self item:directory];
    auto type=itemType(it.attrs);NSString* filename=requiredFilename(name);
    NSString* handle=[self handle:it]?:@"-";
    NSDictionary* reply=[self json:@[@"inode-remove-attrs",dir.inode,filename,it.inode,type==FSItemTypeDirectory?@"directory":@"file",handle]];
    NSDictionary* removed=reply[@"item"];NSDictionary* parent=reply[@"parent"];
    require([removed isKindOfClass:NSDictionary.class] && [parent isKindOfClass:NSDictionary.class],EPROTO,"invalid remove response");
    if(type==FSItemTypeDirectory)it.detached=YES;
    it.attrs=removed;dir.attrs=parent;
    if(itemAttrs)*itemAttrs=[self attributes:it];
    if(parentAttrs)*parentAttrs=[self attributes:dir];
}
- (void)coreRenameItem:(FSItem*)item inDirectory:(FSItem*)source named:(FSFileName*)name
             toNewName:(FSFileName*)newName inDirectory:(FSItem*)destination overItem:(FSItem*)over
             itemAttrs:(FSItemAttributes**)itemAttrs srcAttrs:(FSItemAttributes**)srcAttrs
              dstAttrs:(FSItemAttributes**)dstAttrs overAttrs:(FSItemAttributes**)overAttrs {
    [self writable];auto it=[self item:item],src=[self item:source],dst=[self item:destination];
    RevisionItem* replaced=over?[self item:over]:nil;
    NSString* overInode=replaced?replaced.inode:@"-";
    NSString* overHandle=(replaced && over!=item)?([self handle:replaced]?:@"-"):@"-";
    NSString* filename=requiredFilename(name);NSString* destinationName=requiredFilename(newName);
    NSDictionary* reply=[self json:@[@"inode-rename-attrs",src.inode,filename,dst.inode,destinationName,it.inode,overInode,overHandle]];
    NSDictionary* moved=reply[@"item"];NSDictionary* srcParent=reply[@"source_parent"];NSDictionary* dstParent=reply[@"destination_parent"];
    require([moved isKindOfClass:NSDictionary.class] && [srcParent isKindOfClass:NSDictionary.class] && [dstParent isKindOfClass:NSDictionary.class],EPROTO,"invalid rename response");
    it.attrs=moved;it.parent=dst.number;src.attrs=srcParent;dst.attrs=dstParent;
    if(itemAttrs)*itemAttrs=[self attributes:it];
    if(srcAttrs)*srcAttrs=[self attributes:src];
    if(dstAttrs)*dstAttrs=[self attributes:dst];
    if(replaced && over!=item){
        if(itemType(replaced.attrs)==FSItemTypeDirectory)replaced.detached=YES;
        id overVal=reply[@"over"];
        require([overVal isKindOfClass:NSDictionary.class],EPROTO,"invalid rename over response");
        replaced.attrs=overVal;
        if(overAttrs)*overAttrs=[self attributes:replaced];
    } else if(overAttrs){
        *overAttrs=nil;
    }
}
- (void)loadDirectoryPage:(NSMutableDictionary*)stream {
    uint64_t start=[stream[@"start"] unsignedLongLongValue]+[stream[@"entries"] count];
    NSDictionary* page=[self json:@[@"fs-dir-entries",stream[@"cursor"],@"512"]];NSArray* values=page[@"entries"];
    require([values isKindOfClass:NSArray.class] && values.count<=512 && page[@"eof"]!=nil,EPROTO,"invalid directory page");
    NSMutableArray* entries=[values mutableCopy];
    if(start==0 && [stream[@"dots"] boolValue]){
        [entries insertObject:@{@"dotID":stream[@"parentDotID"],@"name":@".."} atIndex:0];
        [entries insertObject:@{@"dotID":stream[@"dotID"],@"name":@"."} atIndex:0];
    }
    require(entries.count>0 || [page[@"eof"] boolValue],EPROTO,"empty nonterminal directory page");
    stream[@"start"]=@(start);stream[@"entries"]=entries;stream[@"eof"]=page[@"eof"];
}
- (FSDirectoryVerifier)coreEnumerateDirectory:(FSItem*)directory startingAtCookie:(FSDirectoryCookie)cookie
                                     verifier:(FSDirectoryVerifier)verifier
                          providingAttributes:(FSItemGetAttributesRequest*)attributes
                                  usingPacker:(FSDirectoryEntryPacker*)packer {
    FSDirectoryVerifier out=verifier;
    auto dir=[self item:directory];NSMutableDictionary* stream;
    BOOL withDots=attributes==nil && emitsDotEntriesWithoutAttributes();
    if(cookie==FSDirectoryCookieInitial){
        // Retain at most 64 immutable daemon cursors, one page per stream.
        // Evicted verifiers fail explicitly; they never restart on live data.
        if(_streams.count>=64){NSNumber* oldest=[[_streams.allKeys sortedArrayUsingSelector:@selector(compare:)] firstObject];
            [self json:@[@"fs-dir-close",_streams[oldest][@"cursor"]]];[_streams removeObjectForKey:oldest];}
        NSString* cursor=[self json:@[@"inode-dir-open",dir.inode]][@"cursor"];
        stream=[@{@"directory":dir.inode,@"cursor":cursor,@"dots":@(withDots),@"dotID":@(dir.number),@"parentDotID":@(dir.parent),@"attributes":@(attributes!=nil),@"start":@0,@"entries":@[]} mutableCopy];
        try{[self loadDirectoryPage:stream];}catch(...){try{[self json:@[@"fs-dir-close",cursor]];}catch(...){}throw;}
        out=_nextStream++;_streams[@(out)]=stream;
    } else {stream=_streams[@(verifier)];require([stream[@"directory"] isEqual:dir.inode],ESTALE,"directory cookie belongs to another inode");
        require([stream[@"dots"] boolValue]==withDots && [stream[@"attributes"] boolValue]==(attributes!=nil),ESTALE,"directory cookie mode changed");
        if(cookie<[stream[@"start"] unsignedLongLongValue]){
            [self json:@[@"fs-dir-rewind",stream[@"cursor"]]];stream[@"start"]=@0;stream[@"entries"]=@[];
            [self loadDirectoryPage:stream];
        }
    }
    uint64_t index=cookie;
    for(;;){NSArray* entries=stream[@"entries"];uint64_t start=[stream[@"start"] unsignedLongLongValue],end=start+entries.count;
        require(index>=start,ESTALE,"invalid directory cookie");
        if(index>=end){if([stream[@"eof"] boolValue]){require(index==end,ESTALE,"invalid directory cookie");break;}
            [self loadDirectoryPage:stream];continue;}
        NSDictionary* entry=entries[index-start];BOOL dot=entry[@"dotID"]!=nil;
        RevisionItem* it=nil;FSItemType type=FSItemTypeDirectory;FSItemID itemID;
        if(dot)itemID=(FSItemID)[entry[@"dotID"] unsignedLongLongValue];
        else {NSDictionary* snapshot=entry[@"inode"];type=itemType(snapshot);itemID=(FSItemID)[self numberForInode:snapshot[@"inode_id"]];
            if(attributes){it=[RevisionItem new];it.inode=snapshot[@"inode_id"];it.number=itemID;it.parent=dir.number;it.attrs=snapshot;}}
        if(![packer packEntryWithName:[FSFileName nameWithString:entry[@"name"]] itemType:type itemID:itemID nextCookie:index+1 attributes:(attributes && it)?[self attributes:it]:nil])break;
        ++index;
    }
    return out;
}
- (void)coreOpenItem:(FSItem*)item withModes:(FSVolumeOpenModes)modes {
    auto it=[self item:item];auto type=itemType(it.attrs);
    if(type==FSItemTypeSocket)require(false,EOPNOTSUPP,"socket pathname opens are kernel managed");
    if(type==FSItemTypeDirectory){
        require(!(modes&FSVolumeOpenModesWrite),EISDIR,"directory is not writable as a file");
        if((modes&FSVolumeOpenModesRead) && !it.reader && !it.writer)it.reader=[self json:@[@"inode-open",it.inode,@"r"]][@"handle"];
        return;
    }
    BOOL fifo=type==FSItemTypeFIFO;require(fifo || type==FSItemTypeFile || type==FSItemTypeSymlink,ENOTSUP,"unsupported open inode type");
    if((modes&FSVolumeOpenModesWrite) && !it.writer){if(!fifo)[self writable];it.writer=[self json:fifo?@[@"inode-open",it.inode,@"r"]:@[@"inode-open",it.inode,@"rw,positioned-append"]][@"handle"];}
    if((modes&FSVolumeOpenModesRead) && !it.reader && !it.writer)it.reader=[self json:@[@"inode-open",it.inode,@"r"]][@"handle"];
}
- (void)coreCloseItem:(FSItem*)item keepingModes:(FSVolumeOpenModes)modes {
    auto it=[self item:item];
    if(!(modes&FSVolumeOpenModesWrite) && it.writer){
        if((modes&FSVolumeOpenModesRead) && !it.reader) { // preserve an unlinked inode through a read-capable dup
            it.reader=[self json:@[@"fs-dup",it.writer]][@"handle"];}
        [self json:@[@"fs-close",it.writer]];it.writer=nil;
    }
    if(!(modes&FSVolumeOpenModesRead) && it.reader){[self json:@[@"fs-close",it.reader]];it.reader=nil;}
}
- (void)coreReadFromFile:(FSItem*)item offset:(off_t)offset length:(size_t)length intoBuffer:(FSMutableFileDataBuffer*)buffer countOut:(size_t*)countOut itemOut:(RevisionItem**)itemOut {
    if(countOut)*countOut=0;
    require(offset>=0,EINVAL,"negative read offset");auto it=[self item:item];
    require(itemType(it.attrs)!=FSItemTypeFIFO && itemType(it.attrs)!=FSItemTypeSocket,ENOTSUP,"special inode has no byte stream");
    require(itemType(it.attrs)!=FSItemTypeSymlink,EPERM,"symbolic link handle forbids data I/O");
    NSString* handle=[self handle:it];require(handle!=nil,EBADF,"file is not open");
    const auto wanted=MIN(length,buffer.length);size_t count=0;
    while(count<wanted){
        auto data=[self call:@[@"fs-hread",handle,[@(uint64_t(offset)+count) stringValue],[@(MIN(wanted-count,size_t(256*1024))) stringValue]]];
        require(data.size()<=MIN(wanted-count,size_t(256*1024)),EPROTO,"oversized daemon read");if(data.empty())break;
        memcpy(static_cast<unsigned char*>(buffer.mutableBytes)+count,data.data(),data.size());
        count+=data.size();
        if(countOut)*countOut=count;
    }
    if(itemOut)*itemOut=it;
}
- (void)coreWriteContents:(NSData*)contents toFile:(FSItem*)item atOffset:(off_t)offset countOut:(size_t*)countOut itemOut:(RevisionItem**)itemOut {
    if(countOut)*countOut=0;
    require(offset>=0,EINVAL,"negative write offset");auto it=[self item:item];
    require(itemType(it.attrs)!=FSItemTypeFIFO && itemType(it.attrs)!=FSItemTypeSocket,ENOTSUP,"special inode has no byte stream");
    [self writable];require(itemType(it.attrs)!=FSItemTypeSymlink,EPERM,"symbolic link handle forbids data I/O");
    require(it.writer!=nil,EBADF,"file is not open for writing");
    // FSKit can exceed ioSize in a single callback. Complete it using
    // bounded RPCs; ioSize is a preference rather than a request limit.
    require(contents.length==0 || (uint64_t(offset)<=forkfs::maximum_file_bytes && contents.length<=forkfs::maximum_file_bytes-uint64_t(offset)),EFBIG,"file exceeds 1 TiB");
    size_t count=0;
    while(count<contents.length){
        auto length=MIN(contents.length-count,size_t(256*1024));
        const bool last=(count+length==contents.length);
        std::vector<forkfs::String> fields{
            last?"inode-hwriteback-stat":"fs-hwriteback",
            bytes(it.writer),
            forkfs::to_string(uint64_t(offset)+count),
            forkfs::String(static_cast<const char*>(contents.bytes)+count,length),
            _revision?"--revision":"--world",bytes(_view),
            "--session",bytes(_session)};
        auto reply=[self rawRequest:fields];
        if(last)it.attrs=object(reply);
        count+=length;
        if(countOut)*countOut=count;
    }
    if(itemOut)*itemOut=it;
}
- (NSData*)coreGetXattrNamed:(FSFileName*)name ofItem:(FSItem*)item {
    require(name.string!=nil,EINVAL,"invalid UTF-8 extended attribute name");auto it=[self item:item];auto handle=[self handle:it];
    auto data=[self call:@[handle?@"fs-hxattr-get":@"inode-xattr-get",handle?:it.inode,name.string]];
    return [NSData dataWithBytes:data.data() length:data.size()];
}
- (void)coreSetXattrNamed:(FSFileName*)name toData:(NSData*)value onItem:(FSItem*)item policy:(FSSetXattrPolicy)policy {
    [self writable];require(name.string!=nil,EINVAL,"invalid UTF-8 extended attribute name");auto it=[self item:item];auto handle=[self handle:it];
    if(policy==FSSetXattrPolicyDelete){
        it.attrs=[self json:@[handle?@"fs-hxattr-remove-attrs":@"inode-xattr-remove-attrs",handle?:it.inode,name.string]];
    } else {
        require(value!=nil,EINVAL,"missing extended attribute value");require(value.length<=forkfs::maximum_xattr_bytes,E2BIG,"extended attribute exceeds 262143 bytes");
        require(policy==FSSetXattrPolicyAlwaysSet || policy==FSSetXattrPolicyMustCreate || policy==FSSetXattrPolicyMustReplace,EINVAL,"invalid extended attribute policy");
        const char* mode=policy==FSSetXattrPolicyMustCreate?"create":policy==FSSetXattrPolicyMustReplace?"replace":"upsert";
        std::vector<forkfs::String> fields{
            handle?"fs-hxattr-set-attrs":"inode-xattr-set-attrs",
            bytes(handle?:it.inode),bytes(name.string),mode,
            forkfs::String(value.length?static_cast<const char*>(value.bytes):"",value.length),
            _revision?"--revision":"--world",bytes(_view),"--session",bytes(_session)};
        it.attrs=object([self rawRequest:fields]);
    }
}
- (NSArray<FSFileName*>*)coreListXattrsOfItem:(FSItem*)item {
    auto it=[self item:item];auto handle=[self handle:it];
    auto result=[self json:@[handle?@"fs-hxattr-list":@"inode-xattr-list",handle?:it.inode]];
    NSMutableArray<FSFileName*>* names=[NSMutableArray new];
    for(NSString* name in result[@"names"])[names addObject:[FSFileName nameWithString:name]];
    return names;
}
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
- (void)seekWithinItem:(FSItem*)item fromOffset:(off_t)offset region:(FSSeekRegion)region context:(FSContext*)context replyHandler:(void(^)(FSSeekRegionResult*,NSError*))reply API_AVAILABLE(macos(27.0)) {
    __block FSSeekRegionResult* result=nil;NSError* error=[self perform:^{
        require(offset>=0 && (region==FSSeekRegionData || region==FSSeekRegionHole),EINVAL,"invalid seek region");
        RevisionItem* it=[self item:item];
        NSDictionary* value=[self json:@[@"inode-seek-region",it.inode,[@(offset) stringValue],region==FSSeekRegionData?@"data":@"hole",[self handle:it]?:@"-"]];
        result=[[FSSeekRegionResult alloc] initWithReturnedOffset:[value[@"offset"] longLongValue]];
        require(result!=nil,EIO,"invalid seek region result");
    }];reply(result,error);
}
#endif
@end

#pragma mark - RevisionVolume (macOS 26 FSVolumeOperations)

@implementation RevisionVolume
- (void)activateWithOptions:(FSTaskOptions*)options replyHandler:(void(^)(FSItem*,NSError*))reply {
    NSError* e=[self perform:^{[self refresh:_root];}];reply(e?nil:_root,e);
}
- (void)deactivateWithOptions:(FSDeactivateOptions)options replyHandler:(void(^)(NSError*))reply {[self shutdown];reply(nil);}
- (void)setVolumeName:(FSFileName*)name replyHandler:(void(^)(FSFileName*,NSError*))reply {
    __block FSFileName* result=nil;NSError* error=[self perform:^{result=[self coreSetVolumeName:name];}];reply(error?nil:result,error);
}
- (void)getAttributes:(FSItemGetAttributesRequest*)desired ofItem:(FSItem*)item replyHandler:(void(^)(FSItemAttributes*,NSError*))reply {
    __block FSItemAttributes* a=nil;NSError* e=[self perform:^{RevisionItem* it=[self item:item];[self refresh:it];a=[self attributes:it];}];reply(a,e);
}
- (void)setAttributes:(FSItemSetAttributesRequest*)request onItem:(FSItem*)item replyHandler:(void(^)(FSItemAttributes*,NSError*))reply {
    __block FSItemAttributes* a=nil;NSError* e=[self perform:^{a=[self coreSetAttributes:request onItem:item];}];reply(a,e);
}
- (void)lookupItemNamed:(FSFileName*)name inDirectory:(FSItem*)directory replyHandler:(void(^)(FSItem*,FSFileName*,NSError*))reply {
    __block RevisionItem* it=nil;NSError* e=[self perform:^{it=[self coreLookup:name inDirectory:directory];}];reply(it,e?nil:name,e);
}
- (void)readSymbolicLink:(FSItem*)item replyHandler:(void(^)(FSFileName*,NSError*))reply {
    __block FSFileName* name=nil;NSError* e=[self perform:^{auto value=[self call:@[@"inode-readlink",[self item:item].inode]];
        name=[FSFileName nameWithBytes:value.data() length:value.size()];}];reply(name,e);
}
- (void)createItemNamed:(FSFileName*)name type:(FSItemType)type inDirectory:(FSItem*)directory attributes:(FSItemSetAttributesRequest*)request replyHandler:(void(^)(FSItem*,FSFileName*,NSError*))reply {
    __block RevisionItem* result=nil;NSError* e=[self perform:^{result=[self coreCreateItemNamed:name type:type inDirectory:directory attributes:request parentAttrs:nil];}];reply(result,e?nil:name,e);
}
- (void)createSymbolicLinkNamed:(FSFileName*)name inDirectory:(FSItem*)directory attributes:(FSItemSetAttributesRequest*)request linkContents:(FSFileName*)contents replyHandler:(void(^)(FSItem*,FSFileName*,NSError*))reply {
    __block RevisionItem* result=nil;NSError* e=[self perform:^{result=[self coreCreateSymlinkNamed:name inDirectory:directory attributes:request linkContents:contents parentAttrs:nil];}];reply(result,e?nil:name,e);
}
- (void)createLinkToItem:(FSItem*)item named:(FSFileName*)name inDirectory:(FSItem*)directory replyHandler:(void(^)(FSFileName*,NSError*))reply {
    NSError* e=[self perform:^{[self coreCreateLinkToItem:item named:name inDirectory:directory linkAttrs:nil parentAttrs:nil];}];reply(e?nil:name,e);
}
- (void)removeItem:(FSItem*)item named:(FSFileName*)name fromDirectory:(FSItem*)directory replyHandler:(void(^)(NSError*))reply {
    NSError* e=[self perform:^{[self coreRemoveItem:item named:name fromDirectory:directory itemAttrs:nil parentAttrs:nil];}];reply(e);
}
- (void)renameItem:(FSItem*)item inDirectory:(FSItem*)source named:(FSFileName*)name toNewName:(FSFileName*)newName inDirectory:(FSItem*)destination overItem:(FSItem*)over replyHandler:(void(^)(FSFileName*,NSError*))reply {
    NSError* e=[self perform:^{[self coreRenameItem:item inDirectory:source named:name toNewName:newName inDirectory:destination overItem:over itemAttrs:nil srcAttrs:nil dstAttrs:nil overAttrs:nil];}];reply(e?nil:newName,e);
}
- (void)enumerateDirectory:(FSItem*)directory startingAtCookie:(FSDirectoryCookie)cookie verifier:(FSDirectoryVerifier)verifier providingAttributes:(FSItemGetAttributesRequest*)attributes usingPacker:(FSDirectoryEntryPacker*)packer replyHandler:(void(^)(FSDirectoryVerifier,NSError*))reply {
    __block FSDirectoryVerifier out=verifier;NSError* e=[self perform:^{out=[self coreEnumerateDirectory:directory startingAtCookie:cookie verifier:verifier providingAttributes:attributes usingPacker:packer];}];reply(out,e);
}
- (void)openItem:(FSItem*)item withModes:(FSVolumeOpenModes)modes replyHandler:(void(^)(NSError*))reply {
    reply([self perform:^{[self coreOpenItem:item withModes:modes];}]);
}
- (void)closeItem:(FSItem*)item keepingModes:(FSVolumeOpenModes)modes replyHandler:(void(^)(NSError*))reply {
    reply([self perform:^{[self coreCloseItem:item keepingModes:modes];}]);
}
- (void)readFromFile:(FSItem*)item offset:(off_t)offset length:(size_t)length intoBuffer:(FSMutableFileDataBuffer*)buffer replyHandler:(void(^)(size_t,NSError*))reply {
    __block size_t count=0;NSError* e=[self perform:^{[self coreReadFromFile:item offset:offset length:length intoBuffer:buffer countOut:&count itemOut:nil];}];reply(count,e);
}
- (void)writeContents:(NSData*)contents toFile:(FSItem*)item atOffset:(off_t)offset replyHandler:(void(^)(size_t,NSError*))reply {
    __block size_t count=0;NSError* e=[self perform:^{[self coreWriteContents:contents toFile:item atOffset:offset countOut:&count itemOut:nil];}];reply(count,e);
}
- (void)getXattrNamed:(FSFileName*)name ofItem:(FSItem*)item replyHandler:(void(^)(NSData*,NSError*))reply {
    __block NSData* value=nil;NSError* e=[self perform:^{value=[self coreGetXattrNamed:name ofItem:item];}];reply(value,e);
}
- (void)setXattrNamed:(FSFileName*)name toData:(NSData*)value onItem:(FSItem*)item policy:(FSSetXattrPolicy)policy replyHandler:(void(^)(NSError*))reply {
    reply([self perform:^{[self coreSetXattrNamed:name toData:value onItem:item policy:policy];}]);
}
- (void)listXattrsOfItem:(FSItem*)item replyHandler:(void(^)(NSArray<FSFileName*>*,NSError*))reply {
    __block NSArray<FSFileName*>* names=nil;NSError* e=[self perform:^{names=[self coreListXattrsOfItem:item];}];reply(names,e);
}
@end

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
#pragma mark - RevisionVolumeHandler (macOS 27 FSVolumeHandler)

API_AVAILABLE(macos(27.0))
@implementation RevisionVolumeHandler

- (void)activateVolumeWithOptions:(FSTaskOptions*)options replyHandler:(void(^)(FSActivateResult*,NSError*))reply {
    __block FSActivateResult* res=nil;
    NSError* e=[self perform:^{[self refresh:_root];res=[[FSActivateResult alloc] initWithRootItem:_root];require(res!=nil,EIO,"invalid activate result");}];
    reply(res,e);
}
- (void)deactivateVolumeWithOptions:(FSDeactivateOptions)options replyHandler:(void(^)(NSError*))reply {
    [self shutdown];reply(nil);
}
- (void)setVolumeName:(FSFileName*)name context:(FSContext*)context replyHandler:(void(^)(FSVolumeRenameResult*,NSError*))reply {
    __block FSVolumeRenameResult* res=nil;
    NSError* e=[self perform:^{FSFileName* updated=[self coreSetVolumeName:name];res=[[FSVolumeRenameResult alloc] initWithNewName:updated];require(res!=nil,EIO,"invalid volume rename result");}];
    reply(e?nil:res,e);
}
- (void)getAttributes:(FSItemGetAttributesRequest*)desired ofItem:(FSItem*)item context:(FSContext*)context replyHandler:(void(^)(FSGetAttributesResult*,NSError*))reply {
    __block FSGetAttributesResult* res=nil;
    NSError* e=[self perform:^{RevisionItem* it=[self item:item];[self refresh:it];res=[[FSGetAttributesResult alloc] initWithAttributes:[self attributes:it]];require(res!=nil,EIO,"invalid getattr result");}];
    reply(res,e);
}
- (void)setAttributes:(FSItemSetAttributesRequest*)request onItem:(FSItem*)item context:(FSContext*)context replyHandler:(void(^)(FSSetAttributesResult*,NSError*))reply {
    __block FSSetAttributesResult* res=nil;
    NSError* e=[self perform:^{FSItemAttributes* a=[self coreSetAttributes:request onItem:item];res=[[FSSetAttributesResult alloc] initWithAttributes:a freeSpace:FSFreeSpace.noUpdate];require(res!=nil,EIO,"invalid setattr result");}];
    reply(res,e);
}
- (void)lookupItemNamed:(FSFileName*)name inDirectory:(FSItem*)directory context:(FSContext*)context replyHandler:(void(^)(FSLookupItemResult*,NSError*))reply {
    __block FSLookupItemResult* res=nil;
    NSError* e=[self perform:^{RevisionItem* it=[self coreLookup:name inDirectory:directory];res=[[FSLookupItemResult alloc] initWithFoundItem:it itemName:name itemAttributes:[self attributes:it]];require(res!=nil,EIO,"invalid lookup result");}];
    reply(res,e);
}
- (void)readSymbolicLink:(FSItem*)item context:(FSContext*)context replyHandler:(void(^)(FSReadSymlinkResult*,NSError*))reply {
    __block FSReadSymlinkResult* res=nil;
    NSError* e=[self perform:^{RevisionItem* it=[self item:item];
        NSDictionary* reply=[self json:@[@"inode-readlink-attrs",it.inode]];
        auto target=hexDecode(reply[@"target_hex"]);
        NSDictionary* attrs=reply[@"inode"];require([attrs isKindOfClass:NSDictionary.class],EPROTO,"invalid readlink response");
        it.attrs=attrs;
        res=[[FSReadSymlinkResult alloc] initWithContents:[FSFileName nameWithBytes:target.data() length:target.size()] symlinkAttributes:[self attributes:it]];
        require(res!=nil,EIO,"invalid readlink result");
    }];
    reply(res,e);
}
- (void)createItemNamed:(FSFileName*)name type:(FSItemType)type inDirectory:(FSItem*)directory attributes:(FSItemSetAttributesRequest*)request context:(FSContext*)context replyHandler:(void(^)(FSCreateItemResult*,NSError*))reply {
    __block FSCreateItemResult* res=nil;
    NSError* e=[self perform:^{
        FSItemAttributes* parentAttrs=nil;
        RevisionItem* created=[self coreCreateItemNamed:name type:type inDirectory:directory attributes:request parentAttrs:&parentAttrs];
        res=[[FSCreateItemResult alloc] initWithNewItem:created newItemName:name newItemAttributes:[self attributes:created] directoryAttributes:parentAttrs freeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid create result");
    }];
    reply(res,e);
}
- (void)createSymbolicLinkNamed:(FSFileName*)name inDirectory:(FSItem*)directory attributes:(FSItemSetAttributesRequest*)request linkContents:(FSFileName*)contents context:(FSContext*)context replyHandler:(void(^)(FSCreateSymlinkResult*,NSError*))reply {
    __block FSCreateSymlinkResult* res=nil;
    NSError* e=[self perform:^{
        FSItemAttributes* parentAttrs=nil;
        RevisionItem* created=[self coreCreateSymlinkNamed:name inDirectory:directory attributes:request linkContents:contents parentAttrs:&parentAttrs];
        res=(FSCreateSymlinkResult*)[[FSCreateSymlinkResult alloc] initWithNewItem:created newItemName:name newItemAttributes:[self attributes:created] directoryAttributes:parentAttrs freeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid symlink result");
    }];
    reply(res,e);
}
- (void)createLinkToItem:(FSItem*)item named:(FSFileName*)name inDirectory:(FSItem*)directory context:(FSContext*)context replyHandler:(void(^)(FSCreateLinkResult*,NSError*))reply {
    __block FSCreateLinkResult* res=nil;
    NSError* e=[self perform:^{
        FSItemAttributes* linkAttrs=nil;FSItemAttributes* parentAttrs=nil;
        [self coreCreateLinkToItem:item named:name inDirectory:directory linkAttrs:&linkAttrs parentAttrs:&parentAttrs];
        res=[[FSCreateLinkResult alloc] initWithLinkName:name linkAttributes:linkAttrs directoryAttributes:parentAttrs freeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid link result");
    }];
    reply(res,e);
}
- (void)removeItem:(FSItem*)item named:(FSFileName*)name fromDirectory:(FSItem*)directory context:(FSContext*)context replyHandler:(void(^)(FSRemoveItemResult*,NSError*))reply {
    __block FSRemoveItemResult* res=nil;
    NSError* e=[self perform:^{
        FSItemAttributes* itemAttrs=nil;FSItemAttributes* parentAttrs=nil;
        [self coreRemoveItem:item named:name fromDirectory:directory itemAttrs:&itemAttrs parentAttrs:&parentAttrs];
        res=[[FSRemoveItemResult alloc] initWithItemAttributes:itemAttrs directoryAttributes:parentAttrs freeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid remove result");
    }];
    reply(res,e);
}
- (void)renameItem:(FSItem*)item inDirectory:(FSItem*)source named:(FSFileName*)name toNewName:(FSFileName*)newName inDirectory:(FSItem*)destination overItem:(FSItem*)over context:(FSContext*)context replyHandler:(void(^)(FSRenameItemResult*,NSError*))reply {
    __block FSRenameItemResult* res=nil;
    NSError* e=[self perform:^{
        FSItemAttributes* itemAttrs=nil;FSItemAttributes* srcAttrs=nil;FSItemAttributes* dstAttrs=nil;FSItemAttributes* overAttrs=nil;
        [self coreRenameItem:item inDirectory:source named:name toNewName:newName inDirectory:destination overItem:over itemAttrs:&itemAttrs srcAttrs:&srcAttrs dstAttrs:&dstAttrs overAttrs:&overAttrs];
        res=[[FSRenameItemResult alloc] initWithNewName:newName renamedItemAttributes:itemAttrs sourceDirectoryAttributes:srcAttrs destinationDirectoryAttributes:dstAttrs overItemAttributes:overAttrs freeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid rename result");
    }];
    reply(res,e);
}
- (void)enumerateDirectory:(FSItem*)directory startingAtCookie:(FSDirectoryCookie)cookie verifier:(FSDirectoryVerifier)verifier providingAttributes:(FSItemGetAttributesRequest*)attributes usingPacker:(FSDirectoryEntryPacker*)packer context:(FSContext*)context replyHandler:(void(^)(FSEnumerateDirectoryResult*,NSError*))reply {
    __block FSEnumerateDirectoryResult* res=nil;
    NSError* e=[self perform:^{
        FSDirectoryVerifier out=[self coreEnumerateDirectory:directory startingAtCookie:cookie verifier:verifier providingAttributes:attributes usingPacker:packer];
        res=[[FSEnumerateDirectoryResult alloc] initWithVerifier:out];
        require(res!=nil,EIO,"invalid enumerate result");
    }];
    reply(res,e);
}
- (void)openItem:(FSItem*)item withModes:(FSVolumeOpenModes)modes context:(FSContext*)context replyHandler:(void(^)(NSError*))reply {
    reply([self perform:^{[self coreOpenItem:item withModes:modes];}]);
}
- (void)closeItem:(FSItem*)item keepingModes:(FSVolumeOpenModes)modes context:(FSContext*)context replyHandler:(void(^)(NSError*))reply {
    reply([self perform:^{[self coreCloseItem:item keepingModes:modes];}]);
}
- (void)readFromFile:(FSItem*)item offset:(off_t)offset length:(size_t)length intoBuffer:(FSMutableFileDataBuffer*)buffer replyHandler:(void(^)(FSReadFileResult*,NSError*))reply {
    __block FSReadFileResult* res=nil;
    NSError* e=[self perform:^{
        RevisionItem* it=nil;size_t count=0;
        [self coreReadFromFile:item offset:offset length:length intoBuffer:buffer countOut:&count itemOut:&it];
        res=[[FSReadFileResult alloc] initWithBytesRead:count itemAttributes:[self attributes:it]];
        require(res!=nil,EIO,"invalid read result");
    }];
    reply(res,e);
}
- (void)writeContents:(NSData*)contents toFile:(FSItem*)item atOffset:(off_t)offset replyHandler:(void(^)(FSWriteFileResult*,NSError*))reply {
    __block FSWriteFileResult* res=nil;
    NSError* e=[self perform:^{
        RevisionItem* it=nil;size_t count=0;
        [self coreWriteContents:contents toFile:item atOffset:offset countOut:&count itemOut:&it];
        res=[[FSWriteFileResult alloc] initWithBytesWritten:count itemAttributes:[self attributes:it] freeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid write result");
    }];
    reply(res,e);
}
- (void)getXattrNamed:(FSFileName*)name ofItem:(FSItem*)item context:(FSContext*)context replyHandler:(void(^)(FSGetXattrResult*,NSError*))reply {
    __block FSGetXattrResult* res=nil;
    NSError* e=[self perform:^{
        NSData* value=[self coreGetXattrNamed:name ofItem:item];
        res=[[FSGetXattrResult alloc] initWithXattrValue:value];
        require(res!=nil,EIO,"invalid getxattr result");
    }];
    reply(res,e);
}
- (void)setXattrNamed:(FSFileName*)name toData:(NSData*)value onItem:(FSItem*)item policy:(FSSetXattrPolicy)policy context:(FSContext*)context replyHandler:(void(^)(FSSetXattrResult*,NSError*))reply {
    __block FSSetXattrResult* res=nil;
    NSError* e=[self perform:^{
        [self coreSetXattrNamed:name toData:value onItem:item policy:policy];
        res=[[FSSetXattrResult alloc] initWithFreeSpace:FSFreeSpace.noUpdate];
        require(res!=nil,EIO,"invalid setxattr result");
    }];
    reply(res,e);
}
- (void)listXattrsOfItem:(FSItem*)item context:(FSContext*)context replyHandler:(void(^)(FSListXattrsResult*,NSError*))reply {
    __block FSListXattrsResult* res=nil;
    NSError* e=[self perform:^{
        NSArray<FSFileName*>* names=[self coreListXattrsOfItem:item];
        res=[[FSListXattrsResult alloc] initWithXattrNames:names];
        require(res!=nil,EIO,"invalid listxattr result");
    }];
    reply(res,e);
}
@end
#endif
