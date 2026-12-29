// t3k.h: a small TONE3000 API client (https://www.tone3000.com/api) for the Blood UI.
//
// Sign-in is OAuth 2.0 with PKCE: the browser opens TONE3000, which redirects to a one-shot
// HTTP listener on 127.0.0.1. Only a publishable key (t3k_pub_...) is needed; tokens are kept
// in the macOS Keychain. HTTPS goes through NSURLSession.
//
// Every t3k_begin_* call starts one background job and returns at once (-1 if a job is
// already running). Poll with t3k_poll() from the UI thread, then read t3k_result().
//
// Result text is one record per line, fields separated by tabs:
//   T  id title creator gear format models_count downloads favorites sizes makes url description license
//      image tags
//   M  id name size architecture model_url
//   P  page total_pages total
//   S  tone_id                      (the tone picked in TONE3000's own browser)
//   F  saved_file_path              (a finished download)
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  T3K_IDLE = 0,
  T3K_BUSY = 1,
  T3K_DONE = 2,
  T3K_FAILED = -1,
};

// Lists for t3k_begin_list.
enum {
  T3K_LIST_TRENDING = 0,
  T3K_LIST_LATEST = 1,
  T3K_LIST_FAVORITED = 2,
  T3K_LIST_DOWNLOADED = 3,
  T3K_LIST_CREATED = 4,
};

// Loads the saved key and tokens. Call once at start.
void t3k_init(void);

// The publishable key used as the OAuth client_id. Saved in the Keychain.
void t3k_set_client_id(const uint8_t* key, size_t len);
uint64_t t3k_client_id(uint8_t* buf, size_t cap);

int32_t t3k_signed_in(void);
uint64_t t3k_username(uint8_t* buf, size_t cap);
void t3k_sign_out(void);

// prompt: 0 signs in only, 1 opens TONE3000's tone browser ("select_tone") and returns the
// picked tone with its models.
int32_t t3k_begin_sign_in(int32_t prompt);
int32_t t3k_begin_list(int32_t list, int32_t page);
// One page of a list, narrowed by search text and a gear type ("amp-cab", "amp", "cab", "pedal",
// "outboard", "space", "experimental") and by tags ("bass"); any may be empty. Hot with no text
// or tags is public; search text, tags and every other list need a session.
// `creator`, when given, narrows any list to the tones of that TONE3000 username (the search's
// `creators` filter; it needs a session).
int32_t t3k_begin_search(int32_t list, int32_t page, const uint8_t* query, size_t query_len, const uint8_t* gear,
                         size_t gear_len, const uint8_t* tags, size_t tags_len, const uint8_t* creator,
                         size_t creator_len);
int32_t t3k_begin_tone(int64_t tone_id);  // T + M lines for one tone
// Downloads model_url into ~/Music/NAM Blood/TONE3000/<folder>/<name>.<ext>.
int32_t t3k_begin_download(const uint8_t* url, size_t url_len, const uint8_t* folder, size_t folder_len,
                           const uint8_t* name, size_t name_len);
// Stops waiting for the browser.
void t3k_cancel(void);

int32_t t3k_poll(void);
// Blocks up to timeout_ms for the running job. Returns t3k_poll().
int32_t t3k_wait(int32_t timeout_ms);
uint64_t t3k_result(uint8_t* buf, size_t cap);
uint64_t t3k_error(uint8_t* buf, size_t cap);

// Opens an https URL in the default browser. Returns 0 or -1.
// Tone photos, as T3K_IMAGE_SIDE x T3K_IMAGE_SIDE RGBA thumbnails (center-cropped). Returns the
// byte count when ready, 0 while it downloads in the background (call again later), -1 if it
// failed or `cap` is too small. Only https URLs.
#define T3K_IMAGE_SIDE 256
int64_t t3k_image(const uint8_t* url, size_t url_len, uint8_t* buf, size_t cap);
// The app icon as a T3K_IMAGE_SIDE square RGBA image (from the bundle, else icon/ in the
// working folder). Returns the byte count, or -1.
int64_t t3k_app_icon(uint8_t* buf, size_t cap);

// The app's folders: 0 presets, 1 TONE3000 downloads, 2 imported presets, 3 photo cache.
uint64_t t3k_folder(int32_t which, uint8_t* buf, size_t cap);
// Opens folder `which` in Finder, creating it if needed.
int32_t t3k_reveal_folder(int32_t which);
// Bytes of files in folder `which` (and below).
int64_t t3k_folder_bytes(int32_t which);
// Deletes the downloaded photos. Photos on screen stay until the app restarts.
int32_t t3k_clear_photo_cache(void);

int32_t t3k_open_url(const uint8_t* url, size_t len);

#ifdef __cplusplus
}
#endif
