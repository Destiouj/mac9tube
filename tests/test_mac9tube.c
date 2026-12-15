#include "app/local_proxy.h"
#include "app/updater.h"
#include "app/yt_innertube.h"
#include "core/core.h"
#include "media/mp4ref.h"
#include "media/mp4slice.h"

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
        "{\"contents\":["
        "{\"videoRenderer\":{\"videoId\":\"K0HSD_i2DvA\","
        "\"title\":{\"runs\":[{\"text\":\"Daft Punk - Around The World\"}]},"
        "\"ownerText\":{\"runs\":[{\"text\":\"Daft Punk\"}]},"
        "\"lengthText\":{\"simpleText\":\"4:01\"}}},"
        "{\"playlistRenderer\":{\"playlistId\":\"PLMC9KNkIncKtPzgY-5rmhvj7fax8fdxoj\","
        "\"title\":{\"simpleText\":\"Best Classic Hits\"},"
        "\"thumbnails\":[{\"thumbnails\":[{\"url\":\"https://i.ytimg.com/vi/dQw4w9WgXcQ/hqdefault.jpg\"}]}],"
        "\"longBylineText\":{\"runs\":[{\"text\":\"MusicMix\"}]},"
        "\"videoCount\":\"42\"}},"
        "{\"lockupViewModel\":{\"contentId\":\"OLAK5uy_n0123456789abcdef\","
        "\"contentType\":\"LOCKUP_CONTENT_TYPE_PLAYLIST\","
        "\"contentImage\":{\"text\":\"14 videos\"},"
        "\"metadata\":{\"lockupMetadataViewModel\":{"
        "\"title\":{\"content\":\"Discovery Full Album\"},"
        "\"metadata\":{\"contentMetadataViewModel\":{\"metadataRows\":[{\"metadataParts\":["
        "{\"text\":{\"content\":\"Daft Punk\"}}]}]}}}}}"
        "]}";
    YtSearchResult res;
    yt_parse_search_json(sample, strlen(sample), &res);
    CHECK(res.ok);
    CHECK(res.count == 3);
    CHECK(!res.items[0].is_playlist);
    CHECK(strcmp(res.items[0].video_id, "K0HSD_i2DvA") == 0);
    CHECK(strcmp(res.items[0].title, "Daft Punk - Around The World") == 0);
    CHECK(strcmp(res.items[0].author, "Daft Punk") == 0);
    CHECK(strcmp(res.items[0].duration, "4:01") == 0);
    CHECK(res.items[1].is_playlist);
    CHECK(strcmp(res.items[1].playlist_id, "PLMC9KNkIncKtPzgY-5rmhvj7fax8fdxoj") == 0);
    CHECK(strcmp(res.items[1].video_id, "dQw4w9WgXcQ") == 0);
    CHECK(strcmp(res.items[1].title, "Best Classic Hits") == 0);
    CHECK(strcmp(res.items[1].author, "MusicMix") == 0);
    CHECK(strcmp(res.items[1].duration, "42 vid") == 0);
    CHECK(res.items[2].is_playlist);
    CHECK(strcmp(res.items[2].playlist_id, "OLAK5uy_n0123456789abcdef") == 0);
    CHECK(strcmp(res.items[2].title, "Discovery Full Album") == 0);
    CHECK(strcmp(res.items[2].author, "Daft Punk") == 0);
    CHECK(strcmp(res.items[2].duration, "14 vid") == 0);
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
        "{\"itag\":249,\"mimeType\":\"audio/webm; codecs=\\\"opus\\\"\",\"contentLength\":\"115000\","
        "\"url\":\"https://rr1.googlevideo.com/opus249\"},"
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
    CHECK(info.low_audio_itag == 139);
    CHECK(info.low_audio_len == 117526);
    CHECK(strcmp(info.low_audio_url, "https://rr1.googlevideo.com/audio139&x=1") == 0);
    CHECK(info.opus_itag == 249);
    CHECK(info.opus_len == 115000);
    CHECK(strcmp(info.opus_url, "https://rr1.googlevideo.com/opus249") == 0);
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

static void wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put32_b(AuBuf *b, uint32_t v)
{
    uint8_t t[4];
    wr32_be(t, v);
    au_buf_append(b, t, 4);
}

static size_t box_open(AuBuf *b, const char tag[4])
{
    size_t pos = b->len;
    put32_b(b, 0);
    au_buf_append(b, tag, 4);
    return pos;
}

static void box_close(AuBuf *b, size_t pos) { wr32_be((uint8_t *)b->data + pos, (uint32_t)(b->len - pos)); }

static void test_sidx_and_slice(void)
{
    /* 1. Test DASH sidx v0 parser */
    AuBuf db;
    au_buf_init(&db);
    size_t p_ftyp = box_open(&db, "ftyp");
    au_buf_append(&db, "iso5\0\0\0\0", 8);
    box_close(&db, p_ftyp);
    size_t p_moov = box_open(&db, "moov");
    put32_b(&db, 0);
    box_close(&db, p_moov);
    size_t expect_init_end = db.len;
    size_t p_sidx = box_open(&db, "sidx");
    put32_b(&db, 0);          /* ver=0 flags=0 */
    put32_b(&db, 1);          /* ref_id */
    put32_b(&db, 1000);       /* timescale */
    put32_b(&db, 0);          /* ept */
    put32_b(&db, 0);          /* first_offset */
    put32_b(&db, 2);          /* reserved=0, ref_count=2 */
    put32_b(&db, 150000);     /* seg0 size */
    put32_b(&db, 5000);       /* seg0 dur (5s) */
    put32_b(&db, 0x80000000); /* sap */
    put32_b(&db, 160000);     /* seg1 size */
    put32_b(&db, 5000);       /* seg1 dur (5s) */
    put32_b(&db, 0x80000000); /* sap */
    box_close(&db, p_sidx);
    size_t sidx_end = db.len;

    AuDashSidx sidx;
    CHECK(au_mp4_parse_sidx((const uint8_t *)db.data, db.len, &sidx));
    CHECK(sidx.ok && sidx.init_end == expect_init_end && sidx.timescale == 1000 && sidx.seg_count == 2);
    CHECK(sidx.segs[0].offset == sidx_end && sidx.segs[0].size == 150000 && sidx.segs[0].pts == 0);
    CHECK(sidx.segs[1].offset == sidx_end + 150000 && sidx.segs[1].size == 160000 && sidx.segs[1].pts == 5000);
    au_mp4_sidx_free(&sidx);
    au_buf_free(&db);

    /* 2. Test progressive MP4 keyframe slicer (20s video at 1fps, keyframes at 1 and 11) */
    AuBuf mb;
    au_buf_init(&mb);
    size_t pm = box_open(&mb, "moov");
    size_t pmv = box_open(&mb, "mvhd");
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    put32_b(&mb, 1000);  /* timescale */
    put32_b(&mb, 20000); /* duration 20s */
    for (int i = 0; i < 20; i++)
        put32_b(&mb, 0);
    box_close(&mb, pmv);

    size_t pt = box_open(&mb, "trak");
    size_t ptk = box_open(&mb, "tkhd");
    put32_b(&mb, 3);
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    put32_b(&mb, 1);
    put32_b(&mb, 0);
    put32_b(&mb, 20000);
    for (int i = 0; i < 13; i++)
        put32_b(&mb, 0);
    put32_b(&mb, 640u << 16);
    put32_b(&mb, 360u << 16);
    box_close(&mb, ptk);

    size_t pmd = box_open(&mb, "mdia");
    size_t pmdh = box_open(&mb, "mdhd");
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    put32_b(&mb, 1000);
    put32_b(&mb, 20000);
    put32_b(&mb, 0);
    box_close(&mb, pmdh);
    size_t phd = box_open(&mb, "hdlr");
    put32_b(&mb, 0);
    au_buf_append(&mb, "mhlrvide", 8);
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    put32_b(&mb, 0);
    box_close(&mb, phd);

    size_t pmi = box_open(&mb, "minf");
    size_t pst = box_open(&mb, "stbl");
    size_t psd = box_open(&mb, "stsd");
    put32_b(&mb, 0);
    put32_b(&mb, 1);
    size_t pavc = box_open(&mb, "avc1");
    for (int i = 0; i < 20; i++)
        put32_b(&mb, 0);
    box_close(&mb, pavc);
    box_close(&mb, psd);

    size_t ptts = box_open(&mb, "stts");
    put32_b(&mb, 0);
    put32_b(&mb, 1);
    put32_b(&mb, 20);
    put32_b(&mb, 1000);
    box_close(&mb, ptts);

    size_t pss = box_open(&mb, "stss");
    put32_b(&mb, 0);
    put32_b(&mb, 2);
    put32_b(&mb, 1);
    put32_b(&mb, 11);
    box_close(&mb, pss);

    size_t psc = box_open(&mb, "stsc");
    put32_b(&mb, 0);
    put32_b(&mb, 1);
    put32_b(&mb, 1);
    put32_b(&mb, 20);
    put32_b(&mb, 1);
    box_close(&mb, psc);

    size_t psz = box_open(&mb, "stsz");
    put32_b(&mb, 0);
    put32_b(&mb, 5000); /* 5000 bytes per sample */
    put32_b(&mb, 20);
    box_close(&mb, psz);

    size_t pco = box_open(&mb, "stco");
    put32_b(&mb, 0);
    put32_b(&mb, 1);
    put32_b(&mb, 10000); /* starts at byte 10000 */
    box_close(&mb, pco);

    box_close(&mb, pst);
    box_close(&mb, pmi);
    box_close(&mb, pmd);
    box_close(&mb, pt);
    box_close(&mb, pm);

    AuMp4SlicePlan plan;
    CHECK(au_mp4_slice_plan_init(&plan, (const uint8_t *)mb.data, mb.len, 10));
    CHECK(plan.ok && plan.width == 640 && plan.height == 360 && plan.seg_count == 2);
    CHECK(plan.segs[0].v_start == 0 && plan.segs[0].v_end == 10);
    CHECK(plan.segs[0].byte_start == 10000 && plan.segs[0].byte_end == 60000);
    CHECK(plan.segs[1].v_start == 10 && plan.segs[1].v_end == 20);
    CHECK(plan.segs[1].byte_start == 60000 && plan.segs[1].byte_end == 110000);

    size_t seg0_len = 0;
    uint8_t *seg0_moov = au_mp4_slice_build_moov(&plan, 0, &seg0_len);
    CHECK(seg0_moov != NULL && seg0_len > 64 && memcmp(seg0_moov + 4, "moov", 4) == 0);
    au_free(seg0_moov);
    au_mp4_slice_plan_free(&plan);
    au_buf_free(&mb);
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
    test_sidx_and_slice();
    test_local_proxy_parse();
    printf("test_mac9tube: all checks passed\n");
    return 0;
}
