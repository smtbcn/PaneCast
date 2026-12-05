// PaneCast — Windows yayıncısı: async donanım H.264 kodlayıcı (ADR-005).
//
// MF async MFT olay API'siyle sürülür (METransformNeedInput/HaveOutput); girdi D3D11 NV12
// yüzeyidir (kopyasız GPU yolu). BGRA kaynak çerçeveyi VideoProcessorBlt ile girdi
// havuzundaki NV12 dokusuna ölçekler. Çıktı Annex-B erişim biriminde geri döner
// (4 bayt BE uzunluk önekli çıkışta çevrilir — Mac H264Encoder'da ölçülmüş iki sözleşme).
//
// Yazılım çözümleme yedeği yok (ADR-005): donanım async MFT bulunamazsa Open hata verir.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "VideoGeometry.h"

namespace atvm {

/// Mac H264Encoder.Profile karşılığı (kutu: 1080p60 varsayılan).
struct EncodeProfile {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    long long bitrate = 12000000;
};

/// MFT olay pompasının geri çağrısı (tanım .cpp'de, Impl'den sonra).
class H264Callback;

class H264Encoder {
public:
    /// erişim birimi döndürür; frameIndex PTS'tir (fps öniz zaman).
    using OutputFn = std::function<void(const uint8_t* au, size_t len, int frameIndex, bool key)>;

    H264Encoder();
    ~H264Encoder();
    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    /// Async + donanım NV12→H264 kodlayıcı adları (boş dizi = donanım yok → ADR-005 hata).
    static std::vector<std::wstring> EnumerateHardware();

    /// MFT'yi açar; olay pompalı (async) sürüş kullanılır.
    /// `candidate >= 0` yalnız o donanım adayını denetler (-1: aygıtla açılan ilk).
    bool Open(ID3D11Device* dev, const EncodeProfile& profile, OutputFn onOutput,
              std::string* err, int candidate = -1);
    /// Teşhis günlüğü (mediaProbe ilk çıktıları ve olay sayaçlarını basar).
    void SetLog(std::function<void(const std::string&)> log);
    /// BGRA çerçeve → NV12 girdi havuzu → ProcessInput (frameIndex PTS).
    bool Encode(ID3D11Texture2D* bgra, int bgraWidth, int bgraHeight, int frameIndex,
                std::string* err);
    /// TV'nin idr_request'i: sonraki kare anahtar kare olur.
    void ForceKeyframe();
    /// MFT flush + serbest (birleşik, bloklamaz).
    void Stop();

    // Ölçüm (notes §5 paritesinde): kare başına girdi→çıktı gecikmesi.
    double encodeP50Ms() const;
    double encodeP95Ms() const;
    /// Son `n` karenin en uzun kodlama süresi (ms); teşhis satırı için.
    double encodeMaxMs(size_t n) const;
    int produced() const;
    /// Beslenen kare sayısı (kuyruktakiler dahil): üretimle kıyaslanıp tıkanma yeri bulunur.
    int fedCount() const;
    /// ProcessInput'i gerçekten geçmiş kare sayısı (fed - accepted = kuyrukta/red).
    int acceptedCount() const;
    /// Olay pompasının tanısı: geri çağrıya kaç METransformNeedInput/HaveOutput düştü.
    /// Sıfır kalıyorsa sorun kredi mantığında değil, olay tesliminde.
    int eventsNeed() const;
    int eventsHave() const;
    /// Gerçekte etkinleşen donanım kodlayıcının adı (adaylar cihazla denenerek seçilir).
    std::string codecName() const;

private:
    struct Impl;
    friend class H264Callback;   // özel iç türü Impl'e olay pompası erişir
    // Paylasimli: olay geri cagrisi MF is kuyrugundan GEC cagrilabilir; cagri zayif
    // tutar, Impl yok edildiyse sessizce duser (olculen cokme: durdur->yeniden baslat
    // dongusunda 0xc0000409, ham Impl pointer'i kullanimdisi bellege dokunuyordu).
    std::shared_ptr<Impl> impl_;
    std::function<void(const std::string&)> log_;
};

}  // namespace atvm
