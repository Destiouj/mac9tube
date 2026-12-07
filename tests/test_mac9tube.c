#include "app/yt_innertube.h"
#include "media/mp4ref.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_vid_extract(void)
{
    char id[16];
    assert(yt_extract_video_id("dQw4w9WgXcQ", id) && strcmp(id, "dQw4w9WgXcQ") == 0);
    assert(yt_extract_video_id("https://www.youtube.com/watch?v=jNQXAC9IVRw&t=5s", id) &&
           strcmp(id, "jNQXAC9IVRw") == 0);
    assert(yt_extract_video_id("https://youtu.be/K0HSD_i2DvA?si=abc", id) && strcmp(id, "K0HSD_i2DvA") == 0);
    assert(yt_extract_video_id("https://youtube.com/shorts/abcdefghijk", id) && strcmp(id, "abcdefghijk") == 0);
    assert(!yt_extract_video_id("daft punk around the world", id));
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
    assert(res.ok);
    assert(res.count == 1);
    assert(strcmp(res.items[0].video_id, "K0HSD_i2DvA") == 0);
    assert(strcmp(res.items[0].title, "Daft Punk - Around The World") == 0);
    assert(strcmp(res.items[0].author, "Daft Punk") == 0);
    assert(strcmp(res.items[0].duration, "4:01") == 0);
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
    assert(info.ok);
    assert(strcmp(info.title, "Me at the zoo") == 0);
    assert(info.audio_itag == 140);
    assert(info.audio_len == 309288);
    assert(strcmp(info.audio_url, "https://rr1.googlevideo.com/audio140&x=2") == 0);
    assert(info.video_itag == 133);
    assert(strcmp(info.video_label, "240p") == 0);
    assert(!info.video_is_muxed);
    yt_media_info_free(&info);
}

int main(void)
{
    test_vid_extract();
    test_search_parse();
    test_player_parse();
    printf("test_mac9tube: all checks passed\n");
    return 0;
}
