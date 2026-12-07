#include "app/local_proxy.h"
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
        "{\"itag\":160,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400B\\\"\",\"width\":256,\"height\":144,\"qualityLabel\":\"144p\","
        "\"contentLength\":\"195278\",\"url\":\"https://rr1.googlevideo.com/vid160\"},"
        "{\"itag\":133,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400C\\\"\",\"width\":426,\"height\":240,\"qualityLabel\":\"240p\","
        "\"contentLength\":\"433081\",\"url\":\"https://rr1.googlevideo.com/vid133\"},"
        "{\"itag\":134,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D401E\\\"\",\"width\":640,\"height\":360,\"qualityLabel\":\"360p\","
        "\"contentLength\":\"839092\",\"url\":\"https://rr1.googlevideo.com/vid134\"}"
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
    CHECK(info.video_fmt_count == 3);
    const YtVideoFmt *v144 = yt_media_pick_video(&info, 144);
    const YtVideoFmt *v360 = yt_media_pick_video(&info, 360);
    const YtVideoFmt *v720 = yt_media_pick_video(&info, 720);
    CHECK(v144 && v144->itag == 160 && v144->height == 144);
    CHECK(v360 && v360->itag == 134 && v360->height == 360);
    CHECK(v720 && v720->itag == 134 && v720->height == 360); /* falls back to highest <= 720 */
    yt_media_info_free(&info);
}

static void test_playlist_extract_and_parse(void)
{
    char pid[64];
    CHECK(yt_extract_playlist_id("https://www.youtube.com/playlist?list=PLMC9KNkIncKtPzgY-5rmhvj7fax8fdxoj", pid) &&
          strcmp(pid, "PLMC9KNkIncKtPzgY-5rmhvj7fax8fdxoj") == 0);
    CHECK(yt_extract_playlist_id("https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=RDdQw4w9WgXcQ&index=2", pid) &&
          strcmp(pid, "RDdQw4w9WgXcQ") == 0);
    CHECK(yt_extract_playlist_id("PL1234567890abcdef", pid) &&
          strcmp(pid, "PL1234567890abcdef") == 0);
    CHECK(!yt_extract_playlist_id("https://www.youtube.com/watch?v=dQw4w9WgXcQ", pid));
    CHECK(!yt_extract_playlist_id("daft punk homework", pid));

    /* 2026 WEB lockupViewModel format */
    const char *lockup =
        "{\"contents\":{\"lockupViewModel\":{\"contentId\":\"dQw4w9WgXcQ\","
        "\"contentType\":\"LOCKUP_CONTENT_TYPE_VIDEO\","
        "\"contentImage\":{\"thumbnailViewModel\":{\"overlays\":[{\"thumbnailOverlayBadgeViewModel\":"
        "{\"thumbnailBadges\":[{\"thumbnailBadgeViewModel\":{\"text\":\"3:33\"}}]}}]}},"
        "\"metadata\":{\"lockupMetadataViewModel\":{\"title\":{\"content\":\"Never Gonna Give You Up\"},"
        "\"metadata\":{\"contentMetadataViewModel\":{\"metadataRows\":[{\"metadataParts\":["
        "{\"text\":{\"content\":\"Rick Astley\"}}]}]}}}}}}";
    YtSearchResult r1;
    yt_parse_playlist_json(lockup, strlen(lockup), &r1);
    CHECK(r1.ok && r1.is_playlist && r1.count == 1);
    CHECK(strcmp(r1.items[0].video_id, "dQw4w9WgXcQ") == 0);
    CHECK(strcmp(r1.items[0].title, "Never Gonna Give You Up") == 0);
    CHECK(strcmp(r1.items[0].author, "Rick Astley") == 0);
    CHECK(strcmp(r1.items[0].duration, "3:33") == 0);

    /* Classic playlistVideoRenderer format */
    const char *classic =
        "{\"contents\":{\"playlistVideoRenderer\":{\"videoId\":\"jNQXAC9IVRw\","
        "\"title\":{\"runs\":[{\"text\":\"Me at the zoo\"}]},"
        "\"shortBylineText\":{\"runs\":[{\"text\":\"jawed\"}]},"
        "\"lengthText\":{\"simpleText\":\"0:19\"}}}}";
    YtSearchResult r2;
    yt_parse_playlist_json(classic, strlen(classic), &r2);
    CHECK(r2.ok && r2.is_playlist && r2.count == 1);
    CHECK(strcmp(r2.items[0].video_id, "jNQXAC9IVRw") == 0);
    CHECK(strcmp(r2.items[0].title, "Me at the zoo") == 0);
    CHECK(strcmp(r2.items[0].author, "jawed") == 0);
    CHECK(strcmp(r2.items[0].duration, "0:19") == 0);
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

    const char *gh_list =
        "[{\"tag_name\":\"v0.1.11\",\"assets\":[{\"name\":\"Mac9Tube-0.1.11.app.bin\",\"size\":1200000,"
        "\"browser_download_url\":\"https://github.com/Destiouj/mac9tube/releases/download/v0.1.11/Mac9Tube-0.1.11.app.bin\"}]},"
        "{\"tag_name\":\"v0.1.10\",\"assets\":[{\"name\":\"Mac9Tube-0.1.10.app.bin\",\"size\":1150000,"
        "\"browser_download_url\":\"https://github.com/Destiouj/mac9tube/releases/download/v0.1.10/Mac9Tube-0.1.10.app.bin\"}]}]";
    UpRelease list[4];
    int nrel = updater_parse_github_releases(gh_list, strlen(gh_list), list, 4);
    CHECK(nrel == 2);
    CHECK(strcmp(list[0].version, "0.1.11") == 0 && list[0].size == 1200000);
    CHECK(strcmp(list[1].version, "0.1.10") == 0 && list[1].size == 1150000);
}

static void test_local_proxy_parse(void)
{
    const char *req1 = "GET /7/v.mp4 HTTP/1.1\r\nHost: 127.0.0.1:19090\r\nRange: bytes=1024-65535\r\n\r\n";
    ProxyHttpReq pr;
    CHECK(local_proxy_parse_req(req1, strlen(req1), &pr));
    CHECK(pr.ok && !pr.is_head && pr.session_id == 7 && pr.route_idx == 0);
    CHECK(pr.has_range && pr.range_start == 1024 && pr.range_end == 65535);

    const char *req2 = "HEAD /12/a.m4a HTTP/1.1\r\nRange: bytes=4096-\r\n\r\n";
    CHECK(local_proxy_parse_req(req2, strlen(req2), &pr));
    CHECK(pr.ok && pr.is_head && pr.session_id == 12 && pr.route_idx == 1);
    CHECK(pr.has_range && pr.range_start == 4096 && pr.range_end == UINT64_MAX);

    CHECK(local_proxy_parse_content_range("bytes 0-131071/11819388") == 11819388);
    CHECK(local_proxy_parse_content_range("bytes 0-100/*") == 0);

    char hdr[384];
    size_t n = local_proxy_format_resp(hdr, sizeof hdr, true, "video/mp4", 0, 1023, 4096, true);
    CHECK(n > 0 && strstr(hdr, "206 Partial Content") != NULL);
    CHECK(strstr(hdr, "Content-Range: bytes 0-1023/4096") != NULL);
    CHECK(strstr(hdr, "Content-Length: 1024") != NULL);
}

int main(void)
{
    test_vid_extract();
    test_search_parse();
    test_player_parse();
    test_playlist_extract_and_parse();
    test_updater_parse();
    test_local_proxy_parse();
    printf("test_mac9tube: all checks passed\n");
    return 0;
}
