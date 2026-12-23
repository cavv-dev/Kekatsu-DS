#include "networking.h"

#include "config.h"
#include <dswifi9.h>
#include <nds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Keep this small: Wi-Fi isn't serviced while the buffer is written to the SD card
#define BUFFER_SIZE (64 * 1024)
#define WIFI_CONNECT_TIMEOUT 30 // Seconds
#define CONNECT_TIMEOUT 15L // Seconds
#define STALL_TIMEOUT 20L // Seconds
#define MAX_ATTEMPTS 5
// Long transfers can stall after about a minute, so continue on a new connection before that
#define CONNECTION_MAX_TIME 30 // Seconds
#define RETRY_DELAY_FRAMES 120
#define USER_AGENT APP_NAME "/" APP_VERSION " (DS)"

NetworkingInitStatus initNetworking(void)
{
    printf("\n  Starting Wi-Fi...");
    if (!Wifi_InitDefault(INIT_ONLY | WIFI_ATTEMPT_DSI_MODE))
        return NETWORKING_INIT_ERR_WIFI_CONNECT;

    // WFC_CONNECT would wait forever if the access point never answers
    printf("\n  Connecting to Wi-Fi...");
    Wifi_AutoConnect();

    int status = ASSOCSTATUS_DISCONNECTED;
    for (int i = 0; i < WIFI_CONNECT_TIMEOUT * 60; i++) {
        status = Wifi_AssocStatus();
        if (status == ASSOCSTATUS_ASSOCIATED || status == ASSOCSTATUS_CANNOTCONNECT)
            break;
        cothread_yield_irq(IRQ_VBLANK);
    }

    if (status != ASSOCSTATUS_ASSOCIATED)
        return NETWORKING_INIT_ERR_WIFI_CONNECT;

    curl_global_init(CURL_GLOBAL_DEFAULT);

    return NETWORKING_INIT_SUCCESS;
}

static volatile bool stopDownloadSignal = false;

struct WriteData {
    FILE* fp;
    char* buffer;
    size_t bufferPos;
    bool failed;
};

struct ProgressData {
    size_t (*callback)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t);
    curl_off_t offset;
    curl_off_t total;
    time_t startTime;
    bool canRenew;
    bool renew;
};

static bool flushWriteData(struct WriteData* writeData)
{
    if (writeData->bufferPos > 0 && fwrite(writeData->buffer, 1, writeData->bufferPos, writeData->fp) != writeData->bufferPos)
        writeData->failed = true;

    writeData->bufferPos = 0;
    return !writeData->failed;
}

// Returning a value different from the received size makes curl abort the transfer
static size_t writeDataCallback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    struct WriteData* writeData = (struct WriteData*)userdata;
    size_t totalSize = size * nmemb;

    if (stopDownloadSignal)
        return CURL_WRITEFUNC_ERROR;

    if (writeData->bufferPos + totalSize > BUFFER_SIZE && !flushWriteData(writeData))
        return CURL_WRITEFUNC_ERROR;

    if (totalSize > BUFFER_SIZE) {
        if (fwrite(ptr, 1, totalSize, writeData->fp) != totalSize) {
            writeData->failed = true;
            return CURL_WRITEFUNC_ERROR;
        }
    } else {
        memcpy(writeData->buffer + writeData->bufferPos, ptr, totalSize);
        writeData->bufferPos += totalSize;
    }

    return totalSize;
}

// Called by curl even when no data is arriving, so a stalled download can still be cancelled
static int progressCallback(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    struct ProgressData* progressData = (struct ProgressData*)clientp;

    // When resuming, curl only counts the remaining part of the file
    if (dltotal)
        progressData->total = dltotal + progressData->offset;

    if (progressData->callback)
        progressData->callback(NULL, progressData->total, dlnow + progressData->offset, ultotal, ulnow);

    if (stopDownloadSignal)
        return 1;

    if (progressData->canRenew && dlnow > 0 && dlnow < dltotal && time(NULL) - progressData->startTime >= CONNECTION_MAX_TIME) {
        progressData->renew = true;
        return 1;
    }

    return 0;
}

static void setCommonOptions(CURL* curl, const char* url)
{
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, CONNECT_TIMEOUT);
    // Give up when the connection stalls instead of waiting forever
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, STALL_TIMEOUT);
}

DownloadStatus downloadFile(const char* path, const char* url, size_t (*downloadProgressCallback)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t))
{
    stopDownloadSignal = false;

    CURL* curl = curl_easy_init();
    if (!curl)
        return DOWNLOAD_ERR_INIT_FAILED;

    struct WriteData writeData = { 0 };
    writeData.buffer = (char*)malloc(BUFFER_SIZE);
    if (!writeData.buffer) {
        curl_easy_cleanup(curl);
        return DOWNLOAD_ERR_INIT_FAILED;
    }

    writeData.fp = fopen(path, "wb");
    if (!writeData.fp) {
        free(writeData.buffer);
        curl_easy_cleanup(curl);
        return DOWNLOAD_ERR_FILE_OPEN_FAILED;
    }

    struct ProgressData progressData = { .callback = downloadProgressCallback, .canRenew = true };

    setCommonOptions(curl, url);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeDataCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &writeData);

    if (downloadProgressCallback) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progressData);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCallback);
    }

    // Box arts are not worth the wait
    int attempts = downloadProgressCallback ? MAX_ATTEMPTS : 1;
    CURLcode res;

    while (true) {
        progressData.renew = false;
        progressData.startTime = time(NULL);
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, progressData.offset);
        res = curl_easy_perform(curl);
        flushWriteData(&writeData);

        // Not an error, just continue from here on a new connection
        if (progressData.renew && !stopDownloadSignal && !writeData.failed) {
            long position = ftell(writeData.fp);
            if (position > progressData.offset) {
                progressData.offset = position;
                for (int i = 0; i < 30; i++)
                    cothread_yield_irq(IRQ_VBLANK);
                continue;
            }
        }

        if (res == CURLE_OK || res == CURLE_HTTP_RETURNED_ERROR || stopDownloadSignal || writeData.failed || --attempts <= 0)
            break;

        if (res == CURLE_RANGE_ERROR) {
            // The server can't resume, start over
            writeData.fp = freopen(path, "wb", writeData.fp);
            if (!writeData.fp) {
                writeData.failed = true;
                break;
            }
            progressData.offset = 0;
            progressData.canRenew = false;
        } else {
            long position = ftell(writeData.fp);
            if (position < 0) {
                writeData.failed = true;
                break;
            }
            progressData.offset = position;
        }

        for (int i = 0; i < RETRY_DELAY_FRAMES; i++)
            cothread_yield_irq(IRQ_VBLANK);
    }

    if (writeData.fp && fclose(writeData.fp) != 0)
        writeData.failed = true;

    free(writeData.buffer);
    curl_easy_cleanup(curl);

    DownloadStatus status = DOWNLOAD_SUCCESS;
    if (stopDownloadSignal)
        status = DOWNLOAD_STOPPED;
    else if (writeData.failed)
        status = DOWNLOAD_ERR_FILE_WRITE_FAILED;
    else if (res == CURLE_HTTP_RETURNED_ERROR)
        status = DOWNLOAD_ERR_NOT_OK;
    else if (res != CURLE_OK)
        status = DOWNLOAD_ERR_PERFORM_FAILED;

    if (status != DOWNLOAD_SUCCESS)
        unlink(path);

    return status;
}

void stopDownload(void)
{
    stopDownloadSignal = true;
}

struct MemoryWriteData {
    char* result;
    size_t bufferSize;
    size_t currentPos;
};

static size_t memoryWriteCallback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    struct MemoryWriteData* writeData = (struct MemoryWriteData*)userdata;
    size_t total_size = size * nmemb;

    if (writeData->currentPos + total_size >= writeData->bufferSize) {
        total_size = writeData->bufferSize - writeData->currentPos - 1;
    }

    memcpy(writeData->result + writeData->currentPos, ptr, total_size);
    writeData->currentPos += total_size;
    writeData->result[writeData->currentPos] = '\0';

    return total_size;
}

DownloadStatus downloadToString(char* result, size_t bufferSize, const char* url)
{
    CURL* curl = curl_easy_init();
    if (!curl)
        return DOWNLOAD_ERR_INIT_FAILED;

    struct MemoryWriteData writeData;
    writeData.result = result;
    writeData.bufferSize = bufferSize;
    writeData.currentPos = 0;
    result[0] = '\0';

    setCommonOptions(curl, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, memoryWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &writeData);

    CURLcode res = curl_easy_perform(curl);

    if (res != CURLE_OK) {
        curl_easy_cleanup(curl);
        return DOWNLOAD_ERR_PERFORM_FAILED;
    }

    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);

    if (httpCode != 200)
        return DOWNLOAD_ERR_NOT_OK;

    return DOWNLOAD_SUCCESS;
}
