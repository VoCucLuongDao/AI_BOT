#ifndef FREE_MUSIC_H
#define FREE_MUSIC_H

#include <string>

/**
 * Nguon nhac MIEN PHI cho cau "phat mot bai nhac" (khong can key, khong can
 * server rieng): API public cua Deezer.
 *
 *   GET https://api.deezer.com/search?q=<tu khoa>&limit=N
 *   -> {"data":[{"title","artist":{"name"},"preview":"https://cdnt-preview.../x.mp3?hdnea=..."}]}
 *
 * `preview` la MP3 128 kbps, host tra 200/206 TRUC TIEP (khong 302) nen
 * AudioStreamPlayer doc duoc ngay. Gioi han cua API mien phi: moi bai chi co
 * **30 giay** - muon bai day du thi phai cau hinh `music_url` (/stream_pcm).
 */
namespace FreeMusic {

struct Track {
    std::string title;    // "Lac Troi"
    std::string artist;   // "Son Tung M-TP"
    std::string url;      // MP3 truc tiep, het han sau vai phut
};

/** Tim 1 bai theo tu khoa, chon ngau nhien trong vai ket qua dau
 *  (de moi lan hoi "phat nhac" khong ra cung mot bai). */
bool Search(const std::string& query, Track& out);

/** "Phat nhac bat ki": chon ngau nhien 1 chu de nhac Viet roi Search(). */
bool Random(Track& out);

/** true neu chuoi nghia la "bai gi cung duoc" (rong / "bat ky" / "random"...).
 *  Server AI hay gui dung chuoi "Nhac bat ky" trong tag [STREAM:MUSIC:...]. */
bool IsAnySongRequest(const std::string& text);

}  // namespace FreeMusic

#endif  // FREE_MUSIC_H
