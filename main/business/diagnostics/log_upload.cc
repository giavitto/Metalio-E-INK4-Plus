#include "log_upload.h"

// Cloud log upload disabled in clean local build.
LogUploadSessionPtr LogUploadStart() {
    return {};
}

void LogUploadCancel() {}
