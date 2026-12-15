#import <FSKit/FSKit.h>
#if __MAC_OS_X_VERSION_MAX_ALLOWED < 260000
#error "The revision FSKit frontend requires the macOS 26 SDK or newer"
#endif

@interface RevisionVolumeBase : FSVolume <FSVolumeCommonOperations, FSVolumePathConfOperations
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    , FSVolumeSeekRegionHandler
#endif
    >
- (instancetype)initWithRuntimeURL:(NSURL *)url readOnly:(BOOL)readOnly error:(NSError **)error;
- (instancetype)initWithRuntimeURL:(NSURL *)url error:(NSError **)error;
- (FSItem *)testingRootItem;
- (FSItem *)testingItemForInode:(NSString *)inode;
@end

@interface RevisionVolume : RevisionVolumeBase <FSVolumeOperations,
    FSVolumeOpenCloseOperations, FSVolumeReadWriteOperations, FSVolumeXattrOperations, FSVolumeRenameOperations>
@end

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
API_AVAILABLE(macos(27.0))
@interface RevisionVolumeHandler : RevisionVolumeBase <FSVolumeHandler,
    FSVolumeOpenCloseHandler, FSVolumeReadWriteHandler, FSVolumeXattrHandler,
    FSVolumeRenameHandler>
@end
#endif
