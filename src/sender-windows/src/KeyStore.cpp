#include "KeyStore.h"

#include <windows.h>
#include <wincrypt.h>

#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

#include "Json.h"
#include "Text.h"

namespace atvm {
namespace {

std::string Dir() {
    WCHAR buf[MAX_PATH + 1] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n > MAX_PATH) return {};
    std::wstring p(buf, n);
    p += L"\\PaneCast";
    CreateDirectoryW(p.c_str(), nullptr);
    return Narrow(p);
}

/// Süreç çapı kilit: oku-değiştir-yaz yapan her işlev (cast iş parçacığı, eşleştirme işleri, Unut,
/// TV sunucusunun ad kaydı) ve okurlar aynı dosyayı bu kilitle görür. Genel işlevler kilidi tek
/// kez alır; bu dosyadaki iç yardımcılar kilitlemez.
std::mutex& Mu() {
    static std::mutex m;
    return m;
}

std::string StorePath() { return Dir() + "\\store.bin"; }
std::string NamesPath() { return Dir() + "\\paired_names.json"; }

std::string B64Url(const Bytes& raw) {
    std::string s = B64Encode(raw);
    for (char& c : s) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}

// store.bin düz metni: 1. satır device_id, sonra host<TAB>b64.
struct Store {
    std::string deviceId;
    std::map<std::string, std::string> keys;   // host -> b64
};

bool DecryptBlob(const Bytes& in, Bytes& out) {
    // DPAPI girdiye dokunmaz ama DATA_BLOB pbData'sı BYTE* ister (imza const değil).
    DATA_BLOB src{ (DWORD)in.size(), const_cast<BYTE*>(in.data()) };
    DATA_BLOB dst{ 0, nullptr };
    if (!CryptUnprotectData(&src, nullptr, nullptr, nullptr, nullptr, 0, &dst)) return false;
    out.assign(dst.pbData, dst.pbData + dst.cbData);
    LocalFree(dst.pbData);
    return true;
}

bool EncryptBlob(const Bytes& in, Bytes& out) {
    DATA_BLOB src{ (DWORD)in.size(), (BYTE*)in.data() };
    DATA_BLOB dst{ 0, nullptr };
    if (!CryptProtectData(&src, L"Pane Cast", nullptr, nullptr, nullptr, 0, &dst)) return false;
    out.assign(dst.pbData, dst.pbData + dst.cbData);
    LocalFree(dst.pbData);
    return true;
}

/// Mac'teki `.atomic` yazımın karşılığı: geçici dosyaya yaz, sonra yerine taşı. Yarım kalan
/// bir yazım anahtarı bozmasın (çökme/aniden çekilen disk).
bool WriteAtomic(const std::string& path, const Bytes& data) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write((const char*)data.data(), (std::streamsize)data.size());
        f.flush();
        if (!f) return false;
    }
    // Hedefi o an tutan bir tarayıcı/dizinleyici paylaşım ihlali verebilir: kısa aralıkla birkaç
    // kez denenir, olmazsa başarısızlık döner ve çağıran eşleşmeyi geri alır.
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        Sleep(30);
    }
    DeleteFileA(tmp.c_str());
    return false;
}

Store LoadStore() {
    Store st;
    std::ifstream f(StorePath(), std::ios::binary);
    if (!f) return st;
    Bytes enc((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    Bytes plain;
    if (!DecryptBlob(enc, plain)) return st;
    std::string text(plain.begin(), plain.end());
    std::istringstream is(text);
    std::string line;
    bool first = true;
    while (std::getline(is, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (first) { st.deviceId = line; first = false; continue; }
        const size_t tab = line.find('\t');
        if (tab != std::string::npos && tab > 0)
            st.keys[line.substr(0, tab)] = line.substr(tab + 1);
    }
    return st;
}

bool SaveStore(const Store& st) {
    std::string text = st.deviceId + "\n";
    for (const auto& kv : st.keys) text += kv.first + "\t" + kv.second + "\n";
    Bytes plain(text.begin(), text.end());
    Bytes enc;
    if (!EncryptBlob(plain, enc)) return false;
    return WriteAtomic(StorePath(), enc);
}

void WriteNames(const std::map<std::string, std::string>& names) {
    JsonObject o;
    for (const auto& kv : names) o.set(kv.first, kv.second);
    const std::string text = o.dump();
    WriteAtomic(NamesPath(), Bytes(text.begin(), text.end()));
}

std::map<std::string, std::string> ReadNames() {
    std::ifstream f(NamesPath(), std::ios::binary);
    if (!f) return {};
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const auto parsed = ParseFlatJson(text);
    if (!parsed) return {};
    return parsed->strings;
}

std::string LegacyIdPath() { return Dir() + "\\device_id.txt"; }
std::string LegacyPairsDir() { return Dir() + "\\pairs"; }

std::string TrimTail(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

/// `winPair` aracının düz dosyalarını (device_id.txt + pairs\<ip>.bin) depoya katlar.
/// Kimlik kazanma sırası: eski dosya, store.bin'den ÜSTÜN — TV'nin bildiği kimlik odur ve
/// taşınmazsa aynı bilgisayar ikinci bir kayıt gibi görünür, sınırlı yuvayı tüketir (§3.4).
/// Silme kuralı Mac'teki taşımayla aynı: hepsi yazılabildiyse düz dosyalar silinir, depo
/// yazılamadıysa yerinde kalır ve sonraki açılışta yeniden denenir.
std::string MigrateLegacyFiles() {
    Store st = LoadStore();
    bool touched = false;

    std::string legacyId;
    {
        std::ifstream idf(LegacyIdPath(), std::ios::binary);
        if (idf) std::getline(idf, legacyId);
    }
    legacyId = TrimTail(legacyId);
    if (legacyId.size() == 16 && st.deviceId != legacyId) { st.deviceId = legacyId; touched = true; }

    std::vector<std::string> moved;
    WIN32_FIND_DATAA fd;
    const HANDLE h = FindFirstFileA((LegacyPairsDir() + "\\*.bin").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::string path = LegacyPairsDir() + "\\" + fd.cFileName;
            std::ifstream f(path, std::ios::binary);
            Bytes key((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (key.size() != 32) continue;              // yarım/bozuk dosya: dokunma
            const std::string stem(fd.cFileName);
            const size_t dot = stem.rfind('.');
            st.keys[dot == std::string::npos ? stem : stem.substr(0, dot)] = B64Encode(key);
            touched = true;
            moved.push_back(path);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    if (!touched) return {};
    if (!SaveStore(st)) return "DPAPI deposu yazılamadı; düz anahtar dosyaları korunuyor";
    for (const auto& p : moved) DeleteFileA(p.c_str());
    if (legacyId.size() == 16) DeleteFileA(LegacyIdPath().c_str());
    RemoveDirectoryA(LegacyPairsDir().c_str());          // boşsa düşer, doluysa dokunulmaz
    char note[80];
    snprintf(note, sizeof(note), "eski düz anahtarlar DPAPI deposuna taşındı (%d)", (int)moved.size());
    return note;
}

const std::string& PrepareLocked() {
    static const std::string note = MigrateLegacyFiles();
    return note;
}

}  // namespace

std::string KeyStore::Prepare() {
    std::lock_guard<std::mutex> lk(Mu());
    return PrepareLocked();
}

std::string KeyStore::DeviceId() {
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    Store st = LoadStore();
    if (st.deviceId.size() == 16) return st.deviceId;
    const std::string id = B64Url(RandomBytes(12));
    if (id.size() != 16) return {};
    st.deviceId = id;
    SaveStore(st);
    return id;
}

bool KeyStore::KeyFor(const std::string& host, Bytes& out32) {
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    const Store st = LoadStore();
    auto it = st.keys.find(host);
    if (it == st.keys.end()) return false;
    const Bytes key = B64Decode(it->second);
    if (key.size() != 32) return false;
    out32 = key;
    return true;
}

bool KeyStore::IsPaired(const std::string& host) {
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    const Store st = LoadStore();
    return st.keys.count(host) != 0;
}

std::vector<std::string> KeyStore::PairedHosts() {
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    const Store st = LoadStore();
    std::vector<std::string> out;
    for (const auto& kv : st.keys)
        if (B64Decode(kv.second).size() == 32) out.push_back(kv.first);
    return out;
}

bool KeyStore::StoreKey(const std::string& host, const Bytes& key32) {
    if (key32.size() != 32) return false;
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    Store st = LoadStore();
    st.keys[host] = B64Encode(key32);
    return SaveStore(st);
}

bool KeyStore::Remove(const std::string& host, Bytes* removedKey) {
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    Store st = LoadStore();
    if (removedKey) {
        removedKey->clear();
        const auto it = st.keys.find(host);
        if (it != st.keys.end()) {
            const Bytes key = B64Decode(it->second);
            if (key.size() == 32) *removedKey = key;
        }
    }
    if (st.keys.erase(host) != 0 && !SaveStore(st)) return false;   // ad kaydı anahtardan önce düşmez
    auto names = ReadNames();
    if (names.erase(host) != 0) WriteNames(names);
    return true;
}

void KeyStore::StoreName(const std::string& name, const std::string& host) {
    if (host.rfind("127.", 0) == 0) return;   // döngü içi test kaydı listeyi kirletmesin
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    auto names = ReadNames();
    if (names[host] == name) return;
    names[host] = name;
    WriteNames(names);
}

std::map<std::string, std::string> KeyStore::Names() {
    std::lock_guard<std::mutex> lk(Mu());
    return ReadNames();
}

void KeyStore::DropName(const std::string& host) {
    std::lock_guard<std::mutex> lk(Mu());
    PrepareLocked();
    auto names = ReadNames();
    if (names.erase(host) == 0) return;
    WriteNames(names);
}

}  // namespace atvm
