#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// SubscriberNackPolicy -- which received streams may ask the sender to resend a lost packet
// (an RTCP NACK, RFC 4585), decided from the sender's OFFER. No Qt, no GStreamer
// (tests/subscriber_nack_policy_test.cpp); SubscribeWebrtcSrc applies it.
//
// Why (#172; read in the GStreamer 1.28.9 and Janus 1.4.1 sources):
//  - gst-plugins-rs webrtcsrc turns NACK on for EVERY receive transceiver, audio included.
//    webrtcbin copies that into each jitterbuffer's do-retransmission, and rtpsession sends
//    every request as an RTCP NACK without checking what was negotiated. Seen in real call
//    logs: the audio jitterbuffer asked for about 5 packets a second with nothing lost
//    ("[RXSTATS] audio ... lost=0(+0) ... rtx=43(+43)", 2026-12-02).
//  - Janus never answers those: its audio offer has no NACK, so our answer has none and its
//    audio stream does no retransmission (and it keeps only VIDEO packets for resending).
//  - They can also cost the video its answers (read in the sources, not yet confirmed on the
//    wire). Janus files a whole RTCP compound from a receive-only peer under ONE stream, the
//    one named by the first receiver SSRC it finds (janus_rtcp_get_receiver_ssrc), and reads
//    only the first NACK block in it (janus_rtcp_get_nacks). rtpsession puts every stream's
//    NACK into one compound, in the order of its own SSRC table. In an early-feedback
//    compound (no report blocks) whose audio NACK comes first, the video NACK next to it
//    would never be read.
// Switching retransmission off for a stream whose m-section offered no NACK removes both.
// Not covered: a REGULAR compound whose receiver report lists the audio stream first is
// still filed under audio by Janus, video NACK and all; that needs the compound reordered.
//
// "This m-section does NACK" is Janus's own test (sdp.c): any a=rtcp-fb value containing
// "nack", so "nack pli" counts too; matched here without regard to case. Both choices lean
// towards "offered", i.e. towards leaving a stream as it is. The policy only ever switches a
// stream OFF, and only one the offer names: an SSRC the offer does not list stays as it was.

namespace talq {

// One m= section of the offer.
struct OfferMediaNack {
    std::string kind;              // the m= line's media: "audio", "video", "application", ...
    bool nackOffered = false;      // an a=rtcp-fb line of this section mentions "nack"
    std::vector<uint32_t> ssrcs;   // every a=ssrc id of this section, retransmission ones included
};

namespace nackdetail {

inline bool containsNoCase(const std::string &hay, const char *needle)
{
    const std::size_t n = std::char_traits<char>::length(needle);
    if (n == 0 || hay.size() < n) return n == 0;
    for (std::size_t i = 0; i + n <= hay.size(); ++i) {
        std::size_t k = 0;
        for (; k < n; ++k) {
            char c = hay[i + k];
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            if (c != needle[k]) break;
        }
        if (k == n) return true;
    }
    return false;
}

// "a=ssrc:<id> ..." -> id. False for anything that is not a plain decimal 32-bit number
// followed by a space or the end of the line. SSRCs above 2^31 are common (4249582897 in a
// real Janus offer), so this never goes through a signed int.
inline bool parseSsrc(const std::string &rest, uint32_t &out)
{
    uint64_t v = 0;
    std::size_t i = 0;
    for (; i < rest.size() && rest[i] >= '0' && rest[i] <= '9'; ++i) {
        v = v * 10 + uint64_t(rest[i] - '0');
        if (v > 0xFFFFFFFFull) return false;
    }
    if (i == 0 || (i < rest.size() && rest[i] != ' ')) return false;
    out = uint32_t(v);
    return true;
}

} // namespace nackdetail

// The offer's m-sections in order. CRLF and LF line ends both work; lines before the first
// m= line (session level) belong to no section and are ignored.
inline std::vector<OfferMediaNack> parseOfferNack(const std::string &sdp)
{
    std::vector<OfferMediaNack> out;
    std::size_t pos = 0;
    while (pos < sdp.size()) {
        std::size_t end = sdp.find('\n', pos);
        if (end == std::string::npos) end = sdp.size();
        std::string line = sdp.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();

        if (line.rfind("m=", 0) == 0) {
            OfferMediaNack m;
            const std::size_t sp = line.find(' ', 2);
            m.kind = line.substr(2, sp == std::string::npos ? std::string::npos : sp - 2);
            out.push_back(std::move(m));
            continue;
        }
        if (out.empty())
            continue;
        OfferMediaNack &cur = out.back();
        if (line.rfind("a=rtcp-fb:", 0) == 0) {
            if (nackdetail::containsNoCase(line.substr(10), "nack"))
                cur.nackOffered = true;
        } else if (line.rfind("a=ssrc:", 0) == 0) {
            uint32_t id = 0;
            if (!nackdetail::parseSsrc(line.substr(7), id))
                continue;
            bool known = false;
            for (uint32_t s : cur.ssrcs) known = known || s == id;
            if (!known) cur.ssrcs.push_back(id);
        }
    }
    return out;
}

enum class NackVerdict {
    Keep,      // the stream's m-section offered NACK: leave its requests on
    Off,       // it offered none: the sender cannot answer, switch the requests off
    Unknown,   // the offer does not list this SSRC: leave the stream as it is
};

// The verdict for one received stream. A malformed offer that lists the SSRC in two sections
// keeps the requests when either of them offered NACK. kindOut, when given, receives the
// section's media kind ("" for Unknown).
inline NackVerdict nackVerdictFor(const std::vector<OfferMediaNack> &offer, uint32_t ssrc,
                                  std::string *kindOut = nullptr)
{
    NackVerdict v = NackVerdict::Unknown;
    std::string kind;
    for (const OfferMediaNack &m : offer) {
        bool listed = false;
        for (uint32_t s : m.ssrcs) listed = listed || s == ssrc;
        if (!listed) continue;
        if (m.nackOffered) { v = NackVerdict::Keep; kind = m.kind; break; }
        v = NackVerdict::Off;
        kind = m.kind;
    }
    if (kindOut) *kindOut = kind;
    return v;
}

// One log line's worth: "audio [4249582897]: no NACK; video [3901162670 3851362513]: NACK".
// Sections without an SSRC are named too ("application []: no NACK"), so a missing a=ssrc
// line is visible in the log.
inline std::string describeOfferNack(const std::vector<OfferMediaNack> &offer)
{
    std::string s;
    for (const OfferMediaNack &m : offer) {
        if (!s.empty()) s += "; ";
        s += m.kind + " [";
        for (std::size_t i = 0; i < m.ssrcs.size(); ++i) {
            if (i) s += ' ';
            s += std::to_string(m.ssrcs[i]);
        }
        s += m.nackOffered ? "]: NACK" : "]: no NACK";
    }
    return s.empty() ? std::string("no m= sections") : s;
}

} // namespace talq
