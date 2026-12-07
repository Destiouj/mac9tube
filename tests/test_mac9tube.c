#include "app/updater.h"
#include "app/yt_innertube.h"
#include "media/mp4ref.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static void test_vid_extract(void)
{
    char id[16];
    CHECK(yt_extract_video_id("dQw4w9WgXcQ", id) && strcmp(id, "dQw4w9WgXcQ") == 0);
    CHECK(yt_extract_video_id("https://www.youtube.com/watch?v=jNQXAC9IVRw&t=5s", id) &&
          strcmp(id, "jNQXAC9IVRw") == 0);
    CHECK(yt_extract_video_id("https://youtu.be/K0HSD_i2DvA?si=abc", id) && strcmp(id, "K0HSD_i2DvA") == 0);
    CHECK(yt_extract_video_id("https://youtube.com/shorts/abcdefghijk", id) && strcmp(id, "abcdefghijk") == 0);
    CHECK(!yt_extract_video_id("daft punk around the world", id));
}

static void test_search_parse(void)
{
    const char *sample =
        "{\"contents\":{\"videoRenderer\":{\"videoId\":\"K0HSD_i2DvA\","
        "\"title\":{\"runs\":[{\"text\":\"Daft Punk - Around The World\"}]},"
        "\"ownerText\":{\"runs\":[{\"text\":\"Daft Punk\"}]},"
        "\"lengthText\":{\"simpleText\":\"4:01\"}}}}";
    YtSearchResult res;
    yt_parse_search_json(sample, strlen(sample), &res);
    CHECK(res.ok);
    CHECK(res.count == 1);
    CHECK(strcmp(res.items[0].video_id, "K0HSD_i2DvA") == 0);
    CHECK(strcmp(res.items[0].title, "Daft Punk - Around The World") == 0);
    CHECK(strcmp(res.items[0].author, "Daft Punk") == 0);
    CHECK(strcmp(res.items[0].duration, "4:01") == 0);
}

static void test_player_parse(void)
{
    const char *sample =
        "{\"playabilityStatus\":{\"status\":\"OK\"},"
        "\"videoDetails\":{\"title\":\"Me at the zoo\",\"author\":\"jawed\",\"lengthSeconds\":\"19\"},"
        "\"streamingData\":{\"adaptiveFormats\":["
        "{\"itag\":139,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.5\\\"\",\"contentLength\":\"117526\","
        "\"url\":\"https://rr1.googlevideo.com/audio139\\u0026x=1\"},"
        "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\",\"contentLength\":\"309288\","
        "\"url\":\"https://rr1.googlevideo.com/audio140\\u0026x=2\"},"
        "{\"itag\":133,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400C\\\"\",\"qualityLabel\":\"240p\","
        "\"contentLength\":\"433081\",\"url\":\"https://rr1.googlevideo.com/vid133\"}"
        "]}}";
    YtMediaInfo info;
    yt_parse_player_json("jNQXAC9IVRw", sample, strlen(sample), &info);
    CHECK(info.ok);
    CHECK(strcmp(info.title, "Me at the zoo") == 0);
    CHECK(info.audio_itag == 140);
    CHECK(info.audio_len == 309288);
    CHECK(strcmp(info.audio_url, "https://rr1.googlevideo.com/audio140&x=2") == 0);
    CHECK(info.video_itag == 133);
    CHECK(strcmp(info.video_label, "240p") == 0);
    CHECK(!info.video_is_muxed);
    yt_media_info_free(&info);
}

static void test_updater_parse(void)
{
    CHECK(updater_compare_ver("0.1.6", "0.1.5") > 0);
    CHECK(updater_compare_ver("v0.1.5", "0.1.5") == 0);
    CHECK(updater_compare_ver("0.1.4", "0.1.5") < 0);

    const char *gh =
        "{\"tag_name\":\"v0.1.6\",\"body\":\"Fix 403\\nAdd updater\","
        "\"assets\":["
        "{\"name\":\"Mac9Tube-0.1.6.hqx\",\"size\":1479540,"
        "\"browser_download_url\":\"https://github.com/Destiouj/mac9tube/releases/download/v0.1.6/Mac9Tube-0.1.6.hqx\"},"
        "{\"name\":\"Mac9Tube-0.1.6.app.bin\",\"size\":1106304,"
        "\"browser_download_url\":\"https://github.com/Destiouj/mac9tube/releases/download/v0.1.6/Mac9Tube-0.1.6.app.bin\"}"
        "]}";
    UpRelease rel;
    CHECK(updater_parse_github_release(gh, strlen(gh), &rel));
    CHECK(strcmp(rel.version, "0.1.6") == 0);
    CHECK(rel.size == 1106304);
    CHECK(strstr(rel.url, "Mac9Tube-0.1.6.app.bin") != NULL);

    UpRelease red;
    CHECK(updater_parse_redirect_tag("https://github.com/Destiouj/mac9tube/releases/tag/v0.1.9", &red));
    CHECK(strcmp(red.version, "0.1.9") == 0);
    CHECK(strcmp(red.url, "https://github.com/Destiouj/mac9tube/releases/download/v0.1.9/Mac9Tube-0.1.9.app.bin") == 0);
}

int main(void)
{
    test_vid_extract();
    test_search_parse();
    test_player_parse();
    test_updater_parse();
    printf("test_mac9tube: all checks passed\n");
    return 0;
}
