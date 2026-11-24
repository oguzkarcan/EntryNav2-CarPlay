# EntryNav2-CarPlay Araç Ziyareti Rehberi / First Car Visit Checklist

> **Altın Kural / Golden Rule:**
> Araç park halinde, kontak açık (tercihen akü destekli / motor rölantide), yazma sırasında kontağı **kesinlikle kapatmayın**.
> Önce yalnızca salt-okunur teşhis (`car_visit.sh`) → sonra `--compat` → sonra güvenli mod kurulum (`wireless=0, wired=0`, `mfi_i2c` kapalı) → sonra MFi I2C doğrulaması (`i2c_mfi.txt` / isteğe bağlı `--compat-mfi-read`) → sonra yalnızca kablolu (`wired=1`) → en son kablosuz (`wireless=1`).
>
> Car parked, ignition ON, **never turn off ignition** while `/` is mounted `rw`.
> Strict order: read-only probe (`car_visit.sh`) → `--compat` → safe-mode install (`wireless=0, wired=0`, `mfi_i2c` off) → MFi I2C verification (`i2c_mfi.txt` / optional `--compat-mfi-read`) → wired only (`wired=1`) → wireless (`wireless=1`).

---

## Bölüm I — Türkçe Rehber (Adım Adım Kontrol Listesi)

### 1. Yanınıza Alacaklarınız
- **Dizüstü bilgisayar** (SSH + SCP istemcisi kurulu; `build/arm-entrynav2/` çıktıları veya hazırlanan `install-root` paketi + `scripts/probe/` + `scripts/deploy/`).
- **ENET (OBD-to-Ethernet) kablosu** (gerekirse USB-Ethernet dönüştürücü). Varsayılan ünite IP adresi: `169.254.1.0`.
- **Head unit `root` SSH parolası**.
- **iPhone + orijinal/sertifikalı Lightning veya USB-C veri kablosu** (sadece şarj kablosu değil!).
- **İsteğe bağlı USB bellek** (çıktıları kopyalamak için, ancak SCP ile doğrudan dizüstüne çekmek daha kolaydır).

### 2. Sıra 1 — Salt-Okunur Araç Taraması (`car_visit.sh`) *(Disk yazımı YOK)*
Bu adım ünitenin kök dosya sistemine (`/`) hiçbir şey yazmaz; tüm komutlar zaman aşımı (`--timeout 5`) ile çalışır.

1. ENET kablosunu bağlayın, iPhone'u aracın kolçak/konsol USB portuna **takın** (böylece `usb_probe.sh` `0x05ac` tanımlayıcılarını ve `MediaPlayer`/`CARPLAY` sürecinin `/dev/bus/usb/*` sahipliğini görür) ve `carplayd` (ARMv7 derlemesi) ile probe betiklerini `/tmp/` (RAM) altına kopyalayın:
   ```sh
   scp build/arm-entrynav2/carplayd scripts/probe/*.sh root@169.254.1.0:/tmp/
   ssh root@169.254.1.0
   ```
2. Araç içinde `/tmp` altında çalıştırın:
   ```sh
   chmod +x /tmp/carplayd /tmp/car_visit.sh /tmp/bt_probe.sh /tmp/usb_probe.sh
   sh /tmp/car_visit.sh --daemon /tmp/carplayd --out-dir /tmp/visit_out
   cat /tmp/visit_out/carplay-visit-*/SUMMARY.txt
   ```
3. **Neden bu kadar önemli?** `SUMMARY.txt`, [docs/VEHICLE_FACTS.md](VEHICLE_FACTS.md) içindeki her *"needs car"* satırının yanıtını (`libevo_btappl.so` `.dynsym` boyutu `15032` mi `15024` mü, ALPS D-Bus, `wland`, `mdnsd`, `libdns_sd.so.0`, `/dev/net/tun`, `CARPLAY` USB sahipliği, `LayerManagerControl` çözünürlüğü, `/dev/i2c-*` düğümleri, `/proc/*/fd` I2C sahipleri ve `i2c-tools`/kodlama durumu) tek bir `.tar.gz` arşivinde toplar. Varsayılan çalıştırmada **hiçbir I2C veri yolu işlemi (`i2cget`/`i2cset`) yapılmaz**.

### 3. Sıra 2 — Kuru Çalıştırma Uyumluluk Kontrolü (`carplayd --compat`)
`carplayd` henüz sisteme kurulmadan önce RAM içinden (`/tmp`) tüm kütüphaneleri `dlopen`/`dlsym` ile test eder:
```sh
LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
/tmp/carplayd --compat
```
Çıktı satırlarının anlamı:
- `@ok|...|...` — Doğrulandı.
- `@info|...|...` — Bilgilendirme (ör. opsiyonel `libbluetooth` yok, beklenen durum).
- `@warn|...|...` — Dikkat gerektirir ama engellemez (ör. `ap` şu an kapalı/idle).
- `@block|...|...` — **Engelleyici hata** (çıkış kodu `1`).
  - Eğer **sadece** `alps`/`uuid`/`spp` satırları `@block` veriyorsa kablosuz çalışmaz ama kablolu USB çalışabilir; `--wired` ile doğrulayın:
    `/tmp/carplayd --compat --wired`
  - `mfi` satırı varsayılan olarak `@info|mfi|disabled` döner (veriyoluna dokunmaz). `--mfi-i2c=/dev/i2c-0` eklerseniz yalnızca düğüm erişimi ve `I2C_FUNCS` kontrol edilir; `0x00` sürüm yazmacını gerçekten okumak için yalnızca `MediaPlayer`/`CARPLAY` boşta iken `--compat-mfi-read` verin.
  - `libxsvideo`, `libasound`, `libvmostclient`, `libdrm`, `hmi_abi`, `tap`, `usbfs` veya `data_dir` satırlarında `@block` varsa **kuruluma geçmeyin**, günlükleri geliştiriciye gönderin.

### 4. Sıra 3 — Güvenli Modda Kurulum (`install.sh`)
Varsayılan kurulum **`wireless=0` ve `wired=0`** ile kurulur. iDrive menüsünde *Apple CarPlay* görünür ama siz açana kadar Bluetooth'a, Wi-Fi'ye veya iPhone USB cihazlarına dokunmaz.

1. Bilgisayardan `install-layout` staging klasörünü ve `scripts/deploy/` betiklerini `/tmp/carplay-stage` içine kopyalayın:
   ```sh
   scp -r build/arm-entrynav2/install-root scripts/deploy root@169.254.1.0:/tmp/carplay-stage
   ```
2. Önce **dry-run** çalıştırıp her adımı inceleyin (hiçbir dosya değişmez):
   ```sh
   sh /tmp/carplay-stage/deploy/install.sh \
       --stage /tmp/carplay-stage/install-root --mode safe --dry-run
   ```
3. Gerçek kurulumu yapın (değiştirilen dosyalar `/var/local/data/CarPlay/.install-backup/` altına bayt-bayt yedeklenir, `/` geçici `rw` yapılır, `sync` edilir ve `ro` moda geri alınır):
   ```sh
   sh /tmp/carplay-stage/deploy/install.sh \
       --stage /tmp/carplay-stage/install-root --mode safe
   ```
4. Günlük kaydını açıp üniteyi **`systemctl reboot`** ile yeniden başlatın (*önemli: normal kontak kapat/aç üniteyi yeniden başlatmaz ve `HmiMain3D` yeni eklentiyi yalnızca tam `systemctl reboot` sonrası ~3 dakikada yükler*):
   ```sh
   touch /var/local/data/CarPlay/maintenance
   systemctl reboot
   ```
5. Açılış sonrası kontrol (`systemctl reboot` `/tmp/carplay-stage`'i temizler; kalıcı kaldırma kopyası artık `/var/local/data/CarPlay/.install-backup/uninstall.sh` içindedir):
   - iDrive **Media → Apple CarPlay** satırının göründüğünü ve iDrive'ın çökmeden stabil çalıştığını doğrulayın.
   - Güvenlik testi: `touch /var/local/data/CarPlay/killswitch` oluşturup menüden başlatmayı deneyin; `carplayd` anında durup nedenini loglamalıdır. Sonra `rm -f /var/local/data/CarPlay/killswitch` ile kaldırın.

### 5. Sıra 4 — MFi I2C Donanım Doğrulaması (İsteğe Bağlı, `wired=1` Öncesi)
Ayrıntılar için [docs/MFI_AUTH.md](MFI_AUTH.md) belgesine bakın. Güvenli mod kurulumu (`install.sh --mode safe`) `/var/local/data/CarPlay/carplay.conf` içinde `# mfi_i2c=/dev/i2c-0:0x10` satırını yorumlu (kapalı) bırakır:
1. Önce Sıra 1 çıktısındaki `i2c_mfi.txt` dosyasını inceleyin:
   - `/dev/i2c-0` izinleri (`root:mplayer 0660` mı?)
   - `/proc/*/fd` altında `CARPLAY` veya `MediaPlayer` süreci `/dev/i2c-0` tutuyor mu?
   - `i2cget` mevcut mu ve `va_API_APPLE_AUTH_CHIP_ON_OFF` / coding bilgisi görünüyor mu?
2. **Veriyolu Çakışması Uyarısı:** Eğer BMW'nin yerel `CARPLAY` / `MediaPlayer` süreci `/dev/i2c-0` üzerinde aktif olarak MFi yongasıyla konuşuyorsa, iki süreç aynı anda CP 2.0C/3.0 yongasına erişemez (kayıt işaretçisi/imza durumu bozulur). Böyle bir durumda **ilk kablolu USB testinde `mfi_i2c` kapalı kalın** veya rakip yerel CarPlay işleyicisini durdurmadan açmayın.
3. Yalnızca `/dev/i2c-0` güvenli ve boşta olduğunda (çakışan süreç yoksa), chip adresini (`0x10` veya `0x11`) ve sürüm yazmacını (`0x00 != 0x00/0xFF`) doğrulayın:
   ```sh
   /tmp/carplayd --compat --mfi-i2c=/dev/i2c-0 --compat-mfi-read
   # veya probe betiğinde açıkça:
   sh /tmp/car_visit.sh --out-dir /tmp/visit_out_mfi --mfi-read
   ```
4. Doğrulama `@ok|mfi|... addr=0x10 dev_ver=0x...` dönerse `/var/local/data/CarPlay/carplay.conf` içinde `mfi_i2c=/dev/i2c-0:0x10` (veya bulunan adres) satırının yorumunu açabilirsiniz. Aksi halde yorumlu bırakın.

### 6. Sıra 5 — Yalnızca Kablolu USB Modu (`wired=1`)
Kablosuzdan önce mutlaka yalnızca kablolu USB'yi test edin:
1. `/var/local/data/CarPlay/carplay.conf` dosyasında `wired=1` ve `wireless=0` (`detach_usbfs_driver=0`) yapın (MFi doğrulandıysa ve çakışma yoksa `mfi_i2c=/dev/i2c-0:0x10` ekleyin; değilse kapalı bırakın).
2. iPhone'u **veri kablosu** ile bağlayın ve iDrive'dan *Apple CarPlay*'i başlatın.
3. SSH ile kontrol edin:
   - `ip -6 addr show dev carplay0` (TAP arayüzü ve `fe80::/64` link-local IPv6 oluştu mu?)
   - `/tmp/entry-carplay-service.log` içinde `usbfs` çakışma (`MediaPlayer`/`CARPLAY` sahipliği), `I2cMfiAuthProvider` (`mfi_i2c` açıksa) veya `0xAA00`/`0xAA02` MFi AuthProvider mesajı var mı?
   - *(`mfi_i2c` kapalı bırakıldıysa `UnavailableAuthProvider` logu görünmesi normaldir — USB tanımlayıcıları ve NCM/TAP açılışı yine doğrulanır.)*

### 7. Sıra 6 — Kablosuz Mod (`wireless=1`)
Yalnızca `--compat` çıktısında `alps`, `uuid`, `spp`, `libdns_sd`, `ap`, `mdnsd` geçtiyse deneyin:
1. `/var/local/data/CarPlay/carplay.conf` dosyasında `wired=0` ve `wireless=1` yapın.
2. iDrive menüsünden durdurup tekrar başlatın.
3. Kontrol edin:
   - ALPS SPP slot 5 ödünç alımı ve durdurunca geri yüklenmesi (`Stop` sonrası `car_visit.sh` veya loglarla).
   - `iw dev` / `/var/run/hostapd/wlan0` / `dns-sd -B _airplay._tcp local.` üzerinden `_airplay._tcp` yayını.
   - `[wifi-link]` log satırları.

### 8. Günlük Toplama (Log Collection)
Sorun veya başarı sonrası bilgisayardan çekin:
```sh
scp root@169.254.1.0:/tmp/visit_out/carplay-visit-*.tar.gz .
scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
scp root@169.254.1.0:/tmp/entry-carplay-service.log .
```
Test bittikten sonra flash belleği yormamak için logları kapatabilirsiniz:
`rm -f /var/local/data/CarPlay/maintenance`

### 9. Geri Alma / Acil Durum Kurtarma (Rollback)
- **Anında durdurma (flash remount gerekmez):**
  ```sh
  touch /var/local/data/CarPlay/killswitch
  touch /tmp/entry-carplay-service/STOP
  ```
- **Crash-loop korumasını sıfırlama (3 hızlı çökmeden sonra kilitlendiyse):**
  ```sh
  rm -f /tmp/entry-carplay-crash-guard /tmp/entry-carplay-disabled-until-reboot \
        /var/local/data/CarPlay/app-guard /var/local/data/CarPlay/bootguard
  ```
- **Tam kaldırma (değiştirilen dosyaları bayt-bayt geri yükler; yeniden başlatma sonrası `/tmp/carplay-stage` silinse bile kalıcı yedek dizininden çalışır):**
  ```sh
  sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run
  sh /var/local/data/CarPlay/.install-backup/uninstall.sh
  systemctl reboot
  ```
- **iDrive ekranı donarsa:** iDrive ses/güç düğmesini yaklaşık **30 saniye** basılı tutarak üniteyi yeniden başlatın. `/` `rw` kaldıysa `mount -o remount,ro /` veya `systemctl reboot` çalıştırın.

### 10. Geliştiriciye Neler Gönderilmeli?
1. `carplay-visit-*.tar.gz` arşivi (içindeki `SUMMARY.txt`, `i2c_mfi.txt` ve tüm `.txt` raporlarıyla).
2. `carplayd --compat` (ve gerekirse `--compat --wired` / `--compat --mfi-i2c=/dev/i2c-0`) tam çıktısı.
3. `/var/local/data/CarPlay/app.log` ve `/tmp/entry-carplay-service.log`.
4. MFi gözlemleri: `/dev/i2c-0` izinleri, `/proc/*/fd` çıktısında `CARPLAY`/`MediaPlayer` sahipliği, ve güvenliyse `--compat-mfi-read` / `--mfi-read` ile görülen adres (`0x10`/`0x11`) ve sürüm baytı.
5. Her adımda iDrive ekranı ve iPhone ekranında görülen davranış özeti (hangi USB portu kullanıldı, BMW `CARPLAY` süreci USB'yi tuttu mu, ses/görüntü/dokunmatik/ZBE3 tepkisi).

### 11. Ziyaret 2 — Yerel `CARPLAY` / `DDPServer` ve Tak/Çıkar Taraması (`--native` & `--watch`)
Ziyaret 1 (2026-11-21) sonucunda yerel `/usr/local/bin/CARPLAY` sürecinin çalıştığı, `DDPServer` sürecinin `/dev/i2c-0` (`fd 40`) ve `NmeIAP2Link` tuttuğu, `compositor.conf` dosyasının `/etc/layermanager/` altında okunamadığı ve `usb_probe.sh` `/proc/*/fd` taramasının zaman aşımına uğradığı görüldü. Ziyaret 2'de tüm betikleri `/tmp/` altına kopyalayıp **salt-okunur** `--native` + `--watch` modunu çalıştırın:

1. Betikleri kopyalayın (`native_carplay_probe.sh` dahil):
   ```sh
   scp build/arm-entrynav2/carplayd scripts/probe/*.sh root@169.254.1.0:/tmp/
   ssh root@169.254.1.0
   chmod +x /tmp/carplayd /tmp/*.sh
   ```
2. Önce tam Ziyaret 2 paketini alın (`--native`, iPhone bağlı değilken veya takılıyken; kurulum yapmaz):
   ```sh
   sh /tmp/car_visit.sh --daemon /tmp/carplayd --native --out-dir /tmp/visit2_out
   cat /tmp/visit2_out/carplay-visit-*/SUMMARY.txt
   ```
3. Ardından canlı **USB tak/çıkar gözlemi** için `native_carplay_probe.sh --watch 20` çalıştırın:
   - Komutu iPhone **çıkarılmış** durumdayken başlatın.
   - Ekranda `Plug/unplug iPhone now...` uyarısını görünce ~4. saniyede iPhone'u takın, 6–8 saniye bekleyin, sonra çıkarın (her 2 saniyede bir `/proc/<pid>/fd`, USB konfigürasyonu ve `DDPServer` günlüğü örneklenir):
   ```sh
   sh /tmp/native_carplay_probe.sh --out-dir /tmp/visit2_watch --watch 20
   ```
4. İsteğe bağlı: `DDPServer` boşta iken (iPhone USB takılı değilken) MFi çip adresini doğrulamak için:
   ```sh
   LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
   /tmp/carplayd --compat --mfi-i2c=/dev/i2c-0 --compat-mfi-read
   ```
5. Toplanan arşivleri çekin:
   ```sh
   scp root@169.254.1.0:/tmp/visit2_out/carplay-visit-*.tar.gz .
   scp root@169.254.1.0:/tmp/visit2_watch/native_carplay.txt .
   ```

### 12. Ziyaret 3 Özeti ve Ziyaret 4 Kontrol Listesi — Kablolu USB + MFi (`ddp_handoff=1`)
Ziyaret 3 (`2026-11-21 visit 3`) donanım üzerinde şunları doğruladı:
- **MFi çipi mevcut:** `DDPServer` durdurulduğunda `/dev/i2c-0` üzerinde `@ok|mfi|/dev/i2c-0 I2C_FUNCS ok, addr=0x10 dev_ver=0x05`.
- **`DDPServer` davranışı (`KillMode=none`):** `systemctl stop DistributedDeviceProtocol.service` tek başına `DDPServer` sürecini öldürmez. Doğrulanmış `.../MediaPlayer/bin/DDPServer` PID'sine `SIGTERM` göndermek `/dev/i2c-0`'ı boşaltır; ancak sonrasında `systemctl start` veya kontak kapat/aç **`DDPServer`'ı ve Bluetooth müziği geri getirmez** — yalnızca tam **`systemctl reboot`** (~3 dk) geri yükler.
- **Güvenli mod kurulumu & `HmiMain3D`:** `EntryCarPlay` (`32753`) + `EntryAad` (`32752`) kararlı çalıştı, `800x480` yüzey `0x7ec00001` (`genivi-flip-renderorder=1`) ve `older CCS (E5.01, C10/C20)` kilitlendi, `STOP` dosyası temiz çıktı (`0`). Not: yeni eklenti kontakla değil **yalnızca `systemctl reboot`** ile yüklenir.

**Ziyaret 4 Adımları (Yalnızca `/var/local` değişir — `/` yeniden bağlanmaz!):**
1. Yeni derlenen kurulumu yükleyip yeniden başlatın (`install.sh` artık `uninstall.sh` kopyasını `/var/local/data/CarPlay/.install-backup/` içine yazar):
   ```sh
   scp -r build/arm-entrynav2/install-root scripts/deploy root@169.254.1.0:/tmp/carplay-stage
   ssh root@169.254.1.0 'sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe && touch /var/local/data/CarPlay/maintenance && systemctl reboot'
   ```
2. Açılıştan sonra (`/var/local` kalıcı ve yazılabilirdir; `remount` gerekmez) `/var/local/data/CarPlay/carplay.conf` içinde yalnızca şu satırları ayarlayın (`wireless=0` ve `detach_usbfs_driver=0` kalsın):
   ```ini
   enabled=1
   wireless=0
   wired=1
   detach_usbfs_driver=0
   ddp_handoff=1
   ddp_restore=reboot_prompt
   mfi_i2c=/dev/i2c-0:0x10
   ```
   *(Önemli not: `ddp_handoff=1` ile oturum başladığında `DDPServer` durdurulur; CarPlay kapatılsa bile Bluetooth müzik bir sonraki `systemctl reboot`'a kadar geri gelmez ve iDrive menüsü boşta iken `"Apple CarPlay (Reboot for BT audio)"` gösterir.)*
3. iPhone'u orta konsol USB portuna (`3-1`) veri kablosuyla bağlayın ve iDrive'da **Media → Start Apple CarPlay** seçin.
4. SSH üzerinden canlı durumu ve günlükleri toplayın:
   ```sh
   cat /tmp/entry-carplayd-state /tmp/entry-carplayd-ddp-needs-reboot 2>/dev/null
   ip -6 addr show dev carplay0 2>/dev/null
   ls -l /proc/*/fd 2>/dev/null | grep -E 'i2c-0|bus/usb' || true
   tail -n 120 /tmp/entry-carplay-service.log
   scp root@169.254.1.0:/tmp/entry-carplay-service.log .
   scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
   ```
   *USB çakışması görülürse ek olarak:* `sh /tmp/native_carplay_probe.sh --out-dir /tmp/v4_usb --watch 10` ile `vmostAuxInUSB` davranışını kaydedin.
5. **Acil durdurma (Kill switch) & güvenli geri dönüş (BT müziği geri getirme):**
   ```sh
   # Anında durdurma:
   touch /var/local/data/CarPlay/killswitch
   touch /tmp/entry-carplay-service/STOP
   # Güvenli ayarlara geri dön ve BT müziği / DDPServer'ı geri yükle (remount gerekmez):
   # /var/local/data/CarPlay/carplay.conf -> wired=0, ddp_handoff=0, # mfi_i2c=/dev/i2c-0:0x10
   rm -f /var/local/data/CarPlay/killswitch
   systemctl reboot
   ```
   Tam kaldırma için (reboot sonrasında bile): `sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run && sh /var/local/data/CarPlay/.install-backup/uninstall.sh && systemctl reboot`.

---

## Part II — English Guide (Step-by-Step Checklist)

### 1. What to Bring
- **Laptop** with SSH/SCP, built ARMv7 artifacts (`build/arm-entrynav2/carplayd`, `install-root/`), `scripts/probe/`, and `scripts/deploy/`.
- **ENET (OBD-to-Ethernet) cable** (plus Ethernet adapter if needed). Default head-unit IP: `169.254.1.0`.
- **Root SSH password** for the head unit.
- **iPhone + certified Lightning/USB-C data cable** (not charge-only).
- **Optional USB flash drive** (if not pulling logs directly via `scp`).

### 2. Step 1 — Read-Only Vehicle Probe FIRST (`car_visit.sh`)
Zero writes outside one output directory under `/tmp` (RAM); every command has a strict timeout (`--timeout 5`).

1. Plug the iPhone into the center-console/armrest USB port (so `usb_probe.sh` captures `0x05ac` descriptors and `MediaPlayer`/`CARPLAY` FD ownership), then copy `carplayd` + probe scripts to `/tmp/`:
   ```sh
   scp build/arm-entrynav2/carplayd scripts/probe/*.sh root@169.254.1.0:/tmp/
   ssh root@169.254.1.0
   ```
2. Run on the unit:
   ```sh
   chmod +x /tmp/carplayd /tmp/car_visit.sh /tmp/bt_probe.sh /tmp/usb_probe.sh
   sh /tmp/car_visit.sh --daemon /tmp/carplayd --out-dir /tmp/visit_out
   cat /tmp/visit_out/carplay-visit-*/SUMMARY.txt
   ```
3. `SUMMARY.txt` maps every *"Unverified (needs car)"* row in [docs/VEHICLE_FACTS.md](VEHICLE_FACTS.md) plus `/dev/i2c-*` MFi hardware inventory (`i2c_mfi.txt`, `/proc/*/fd` owners, `i2c-tools`, coding refs) to exact output files and lines, packed into one timestamped `.tar.gz`. Default mode runs **zero I2C bus transactions** (`i2cget`/`i2cset` are never invoked unless `--mfi-read` is explicitly passed).

### 3. Step 2 — Dry-Run Compatibility Self-Check (`carplayd --compat`)
Runs from `/tmp` (RAM) without modifying flash:
```sh
LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
/tmp/carplayd --compat
```
- `@ok` / `@info` / `@warn`: non-blocking.
- `@block`: exit code `1`.
  - If `@block` appears **only** on `alps`/`uuid`/`spp`, wireless is unsupported on this BT build, while wired USB may still work — re-run `/tmp/carplayd --compat --wired`.
  - By default `mfi` emits `@info|mfi|disabled` without touching `/dev/i2c-*`. Passing `--mfi-i2c=/dev/i2c-0` checks device access & `I2C_FUNCS` only; register `0x00` is read **only** if `--compat-mfi-read` is explicitly added (when `MediaPlayer`/`CARPLAY` is idle).
  - If `@block` appears on `libxsvideo`, `libasound`, `libvmostclient`, `libdrm`, `hmi_abi`, `tap`, `usbfs`, or `data_dir`, **do not install**; send the output and tarball back.

### 4. Step 3 — Install in Safe Mode (`install.sh`)
Safe mode installs `/var/local/data/CarPlay/carplay.conf` with **`wireless=0`**, **`wired=0`**, **`detach_usbfs_driver=0`**, and `# mfi_i2c=/dev/i2c-0:0x10` commented out.
1. Copy staged artifacts and deploy scripts to `/tmp/carplay-stage`:
   ```sh
   scp -r build/arm-entrynav2/install-root scripts/deploy root@169.254.1.0:/tmp/carplay-stage
   ```
2. Preview every action with `--dry-run` first:
   ```sh
   sh /tmp/carplay-stage/deploy/install.sh \
       --stage /tmp/carplay-stage/install-root --mode safe --dry-run
   ```
3. Run the install (backs up existing files into `/var/local/data/CarPlay/.install-backup/` and copies `uninstall.sh` + `manifest.txt` there so uninstall keeps working after reboot):
   ```sh
   sh /tmp/carplay-stage/deploy/install.sh \
       --stage /tmp/carplay-stage/install-root --mode safe
   touch /var/local/data/CarPlay/maintenance
   systemctl reboot
   ```
   *(Important: a normal ignition off/on cycle does **not** reboot `HU_ENTRYNAV2`; `HmiMain3D` only loads newly installed plugins after an explicit `systemctl reboot`, which takes ~3 minutes and wipes `/tmp/carplay-stage`.)*
4. Verify after reboot:
   - **Media → Apple CarPlay** appears in iDrive and iDrive remains stable.
   - Verify kill switch: `touch /var/local/data/CarPlay/killswitch` -> starting CarPlay exits immediately (`78`) and logs why; then `rm -f /var/local/data/CarPlay/killswitch`.

### 5. Step 4 — MFi I2C Hardware Verification (Optional, Before Enabling Wired)
See [docs/MFI_AUTH.md](MFI_AUTH.md) for protocol and bus-sharing details.
1. Review `i2c_mfi.txt` from Step 1:
   - Check `/dev/i2c-0` permissions (`root:mplayer 0660`), whether `CARPLAY` or `MediaPlayer` holds `/dev/i2c-0` open in `/proc/*/fd`, `i2c-tools` availability, and any readable coding references.
2. **Bus-Sharing Risk:** Linux `i2c-dev` does not serialize multi-step CP 2.0C/3.0 transactions across processes. If BMW `CARPLAY`/`MediaPlayer` actively polls `/dev/i2c-0`, **leave `mfi_i2c` disabled** for the initial USB descriptor check or stop the competing native handler before enabling it.
3. Only if `/dev/i2c-0` is idle/safe to probe, verify chip address (`0x10` or `0x11`) and device version register `0x00`:
   ```sh
   /tmp/carplayd --compat --mfi-i2c=/dev/i2c-0 --compat-mfi-read
   # or via car_visit.sh with explicit opt-in:
   sh /tmp/car_visit.sh --out-dir /tmp/visit_out_mfi --mfi-read
   ```
4. If `@ok|mfi|... addr=0x10 dev_ver=0x...` succeeds, uncomment/set `mfi_i2c=/dev/i2c-0:0x10` (or the detected bus/address) in `/var/local/data/CarPlay/carplay.conf`. Otherwise leave it commented out.

### 6. Step 5 — Enable Wired Only (`wired=1`)
1. Edit `/var/local/data/CarPlay/carplay.conf`: set `wired=1` and keep `wireless=0`, `detach_usbfs_driver=0` (keep `mfi_i2c` enabled only if verified safe in Step 4).
2. Connect iPhone via USB data cable and press *Start Apple CarPlay*.
3. Check `ip -6 addr show dev carplay0` and `/tmp/entry-carplay-service.log` for USB descriptor selection, `MediaPlayer`/`CARPLAY` `usbfs` coexistence, TAP creation, and iAP2/`0xAA00` diagnostics (`I2cMfiAuthProvider` if `mfi_i2c` is enabled, or `UnavailableAuthProvider` if left off).

### 7. Step 6 — Enable Wireless (`wireless=1`)
Proceed only if `--compat` passed `alps`/`uuid`/`spp`/`libdns_sd`/`ap`/`mdnsd`:
1. Edit `/var/local/data/CarPlay/carplay.conf`: set `wired=0`, `wireless=1`.
2. Restart CarPlay from the iDrive menu.
3. Verify ALPS slot 5 borrow & restore on stop, `wlan0` AP / `wland`, `_airplay._tcp` via `dns-sd -B _airplay._tcp local.`, and `[wifi-link]` logs.

### 8. Collecting Logs & Rollback
- **Pull logs:**
  ```sh
  scp root@169.254.1.0:/tmp/visit_out/carplay-visit-*.tar.gz .
  scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
  scp root@169.254.1.0:/tmp/entry-carplay-service.log .
  ```
- **Immediate kill switch (no flash remount):**
  ```sh
  touch /var/local/data/CarPlay/killswitch
  touch /tmp/entry-carplay-service/STOP
  ```
- **Reset crash-loop guard (after 3 rapid crashes in 120s):**
  ```sh
  rm -f /tmp/entry-carplay-crash-guard /tmp/entry-carplay-disabled-until-reboot \
        /var/local/data/CarPlay/app-guard /var/local/data/CarPlay/bootguard
  ```
- **Full byte-for-byte uninstall (works even after `systemctl reboot` wipes `/tmp/carplay-stage`, using the persistent copy in `/var/local/data/CarPlay/.install-backup/`):**
  ```sh
  sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run
  sh /var/local/data/CarPlay/.install-backup/uninstall.sh
  systemctl reboot
  ```
- **If iDrive freezes:** hold the iDrive volume/power knob for ~30 seconds to force a reboot.

### 9. What to Send Back to the Developer
1. The `carplay-visit-*.tar.gz` archive (containing `SUMMARY.txt`, `i2c_mfi.txt`, and all probe reports).
2. Full `carplayd --compat` (and `--compat --wired` / `--compat --mfi-i2c=/dev/i2c-0` if applicable) output.
3. `/var/local/data/CarPlay/app.log` and `/tmp/entry-carplay-service.log`.
4. MFi I2C findings: `/dev/i2c-0` permissions, `/proc/*/fd` owner (`CARPLAY`/`MediaPlayer`), and if `--compat-mfi-read` / `--mfi-read` was safely run, the detected address (`0x10`/`0x11`) and `dev_ver`.
5. Notes on which USB port was used and observed behavior at Steps 3, 4, 5, and 6.

### 10. Visit 2 — Native `CARPLAY` / `DDPServer` & Plug/Unplug Watch (`--native` & `--watch`)
Visit 1 (`2026-11-21`) confirmed native `/usr/local/bin/CARPLAY` is running idle, `DDPServer` holds `/dev/i2c-0` (`fd 40`) and runs `NmeIAP2Link`, `/etc/layermanager/compositor.conf` is unreadable, `vmostctl` needs `LD_LIBRARY_PATH=/usr/local/lib:...`, and `usb_probe.sh`'s old `/proc/*/fd` scan timed out (`[rc=143]`). Visit 2 scripts fix those bottlenecks and add read-only native inspection (`native_carplay_probe.sh`, see [docs/COEXISTENCE.md](COEXISTENCE.md)):

1. Copy all updated probe scripts (including `native_carplay_probe.sh`) to `/tmp/`:
   ```sh
   scp build/arm-entrynav2/carplayd scripts/probe/*.sh root@169.254.1.0:/tmp/
   ssh root@169.254.1.0
   chmod +x /tmp/carplayd /tmp/*.sh
   ```
2. Run the full read-only Visit 2 capture (`--native` adds `native_carplay.txt` to the archive and `SUMMARY.txt`):
   ```sh
   sh /tmp/car_visit.sh --daemon /tmp/carplayd --native --out-dir /tmp/visit2_out
   cat /tmp/visit2_out/carplay-visit-*/SUMMARY.txt
   ```
3. Run the 20-second live plug/unplug watch (`--watch 20`, samples every 2s):
   - Start with the iPhone **unplugged**.
   - Once `native_carplay_probe.sh: WATCH MODE ... -- plug/unplug iPhone now` appears, plug the iPhone into the console USB port at ~4s, leave it connected for 6–8s, then unplug it before the 20s window ends:
   ```sh
   sh /tmp/native_carplay_probe.sh --out-dir /tmp/visit2_watch --watch 20
   ```
4. Optional (ONLY with the iPhone **unplugged**, when `DDPServer` is idle): check whether `/dev/i2c-0` answers on `0x10` or `0x11`:
   ```sh
   LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
   /tmp/carplayd --compat --mfi-i2c=/dev/i2c-0 --compat-mfi-read
   ```
5. Pull Visit 2 artifacts back to your laptop:
   ```sh
   scp root@169.254.1.0:/tmp/visit2_out/carplay-visit-*.tar.gz .
   scp root@169.254.1.0:/tmp/visit2_watch/native_carplay.txt .
   ```

### 11. Visit 3 Findings & Visit 4 Checklist — Wired USB + MFi (`ddp_handoff=1`)
Visit 3 (`verified 2026-11-21 visit 3`) confirmed on hardware:
- **MFi CP verified:** `@ok|mfi|/dev/i2c-0 I2C_FUNCS ok, addr=0x10 dev_ver=0x05` (with `DDPServer` stopped).
- **`DDPServer` (`DistributedDeviceProtocol.service`) behavior:** Unit uses `KillMode=none`, no `ExecStop`, `Restart=no`, `WatchdogSec=75`, `User=auxmms`, `Group=mplayer`, `WantedBy=unfocussed.target`. `systemctl stop` alone does **not** terminate `DDPServer`. Explicit `SIGTERM` to `.../MediaPlayer/bin/DDPServer` frees `/dev/i2c-0`, **but `systemctl start` and ignition off/on do not restore `/dev/i2c-0` or Bluetooth music** — only `systemctl reboot` (~3 min) restores them.
- **Safe-mode deploy verified:** 10 `REMOVE` / 0 `RESTORE`, `HmiMain3D` loaded `EntryCarPlay` (`32753`) alongside `EntryAad` (`32752`) **after `systemctl reboot`** (not ignition), `800x480` video (`0x7ec00001` / `0x80000000`, `genivi-flip-renderorder=1`, `omapdrm` dma-buf OK), `older CCS (E5.01, C10/C20)`, and `STOP` clean exit (`0`) + 3 s relaunch.

**Visit 4 Checklist (`/var/local` only — no root `/` remount required!):**
1. Install updated binaries (`install.sh` persists `uninstall.sh` + `manifest.txt` into `/var/local/data/CarPlay/.install-backup/`) and reboot with `systemctl reboot`:
   ```sh
   scp -r build/arm-entrynav2/install-root scripts/deploy root@169.254.1.0:/tmp/carplay-stage
   ssh root@169.254.1.0 'sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe && touch /var/local/data/CarPlay/maintenance && systemctl reboot'
   ```
2. After reboot, edit persistent `/var/local/data/CarPlay/carplay.conf` (no remount needed; leave `wireless=0` and `detach_usbfs_driver=0`):
   ```ini
   enabled=1
   wireless=0
   wired=1
   detach_usbfs_driver=0
   ddp_handoff=1
   ddp_restore=reboot_prompt
   mfi_i2c=/dev/i2c-0:0x10
   ```
   *(Expectation: starting CarPlay with `ddp_handoff=1` stops `DDPServer` for `/dev/i2c-0`; BT music remains off after session end until `systemctl reboot`, and the idle iDrive entry/row + `/tmp/entry-carplayd-ddp-needs-reboot` display `"Apple CarPlay (Reboot for BT audio)"`.)*
3. Plug iPhone via USB data cable into center console port `3-1` and press **Media → Start Apple CarPlay**.
4. Inspect live state & collect logs:
   ```sh
   cat /tmp/entry-carplayd-state /tmp/entry-carplayd-ddp-needs-reboot 2>/dev/null
   ip -6 addr show dev carplay0 2>/dev/null
   ls -l /proc/*/fd 2>/dev/null | grep -E 'i2c-0|bus/usb' || true
   tail -n 120 /tmp/entry-carplay-service.log
   scp root@169.254.1.0:/tmp/entry-carplay-service.log .
   scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
   ```
   *(If `usb-bridge` reports `usbfs` contention or `0xc0/0x52` stall, capture a 10s watch via `native_carplay_probe.sh --out-dir /tmp/v4_usb --watch 10`.)*
5. **Kill switch & revert (`wired=0`, `ddp_handoff=0`) + BT music recovery:**
   ```sh
   # Immediate stop without flash remount:
   touch /var/local/data/CarPlay/killswitch
   touch /tmp/entry-carplay-service/STOP
   # Revert /var/local/data/CarPlay/carplay.conf back to safe defaults:
   #   wired=0, ddp_handoff=0, and comment # mfi_i2c=/dev/i2c-0:0x10
   rm -f /var/local/data/CarPlay/killswitch
   systemctl reboot
   ```
   Full byte-for-byte uninstall after any reboot: `sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run && sh /var/local/data/CarPlay/.install-backup/uninstall.sh && systemctl reboot`.

### 12. Visit 4 Findings & Visit 5 Checklist — Kernel Driver Detach, Config Switch & Retry Backoff
Visit 4 (`2026-11-21 visit 4`) exercised the first live wired iPhone (`05ac:12a8`) session on `HU_ENTRYNAV2`:
- **Worked:** `ddp_handoff=1` freed `/dev/i2c-0`, `mfi-i2c` detected the CP at `0x10` (`dev=0x05 fw=0x01 proto=2.0 id=0x00000200`), and `0xc0/0x52` switched the iPhone from 4 configs (`003/002`) to 6 configs (`003/003`).
- **Root causes fixed for Visit 5:**
  1. Linux kernel quirk (`usb 3-1: use iap configuration`) left the re-enumerated iPhone on `bConfigurationValue=2` (Audio+HID iAP, interfaces 0–2) with kernel drivers (`snd-usb-audio`, `usbhid`) bound, while CarPlay CDC-NCM (`02/0d` + `0a/00/01` alt 1) + USBMUX (`ff/fe/02`) + Apple Ethernet (`ff/fd/01`) reside in `bConfigurationValue=6` (no `ff/f0` bulk iAP2 interface exists). `UsbHost::switchConfiguration()` now detaches kernel drivers (never `"usbfs"`) on the active config's interfaces via `USBDEVFS_DISCONNECT` before `USBDEVFS_SETCONFIGURATION` with bounded `EBUSY` retry and `GET_CONFIGURATION` verification, and `UsbCarPlayBridge` claims both USBMUX/iAP2 and CDC-NCM interfaces.
  2. Tight retry loop (~209 TAP `carplay0` up/down cycles and ~59 `did not claim interface 3` dmesg warnings in ~90s) replaced by exponential backoff (`1s -> 2s -> 4s -> 8s -> 16s -> 30s` cap, giving up after 8 attempts with HMI status `"Apple CarPlay: USB Error"` / `"USB failed - restart CarPlay"`).
  3. `uninstall.sh` now treats `mount -o remount,ro /` failure (`rc=32` while `HmiMain3D` still maps the deleted `.so`) as non-fatal with a clear `systemctl reboot` reminder, and cleans up runtime data files (`app-guard`, `usb`, etc.) in `/var/local/data/CarPlay`.

**Visit 5 Runbook (English):**
1. **Unpack the visit-5 package on your laptop and copy staged files to `/tmp/carplay-stage`:**
   ```sh
   tar -xzf carplay-visit.tar.gz
   scp -r carplay-visit/install-root carplay-visit/deploy carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage
   ```
   *(Optional pre-check from RAM: `ssh root@169.254.1.0 'LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat --wired'` and verify `@ok|lockdown_ssl|`.)*
2. **Uninstall any previous installation (`--dry-run` first):**
   ```sh
   ssh root@169.254.1.0 '
     if [ -x /var/local/data/CarPlay/.install-backup/uninstall.sh ]; then
       sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run &&
       sh /var/local/data/CarPlay/.install-backup/uninstall.sh
     else
       echo "no previous install backup found"
     fi
   '
   ```
3. **Install updated ARMv7 artifacts in safe mode (`--dry-run` first), then `systemctl reboot`:**
   ```sh
   ssh root@169.254.1.0 '
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run &&
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe &&
     touch /var/local/data/CarPlay/maintenance &&
     systemctl reboot
   '
   ```
   *(Wait ~3 minutes for full `HU_ENTRYNAV2` reboot; normal ignition off/on does not reload `HmiMain3D` plugins.)*
4. **After reboot, verify `/` is `ro`, back up `/var/local/data/CarPlay/carplay.conf`, and enable wired + MFi + DDP handoff:**
   ```sh
   ssh root@169.254.1.0 '
     grep " / " /proc/mounts &&
     cp -p /var/local/data/CarPlay/carplay.conf /var/local/data/CarPlay/carplay.conf.bak &&
     cat <<'\''EOF'\'' > /var/local/data/CarPlay/carplay.conf
   enabled=1
   wireless=0
   wired=1
   detach_usbfs_driver=0
   ddp_handoff=1
   ddp_restore=reboot_prompt
   mfi_i2c=/dev/i2c-0:0x10
   crash_guard_max=3
   crash_guard_window_sec=120
   crash_guard_stable_sec=120
   EOF
     cat /var/local/data/CarPlay/carplay.conf
   '
   ```
5. **Run a ~240 s capture while plugging the iPhone, starting CarPlay, and tapping Trust on the iPhone:**
   ```sh
   ssh root@169.254.1.0 '
     dmesg -c >/dev/null
     mkdir -p /tmp/v5_out
     i=0
     while [ "$i" -lt 48 ]; do
       echo "=== SAMPLE $i $(date) ===" >> /tmp/v5_out/poll.txt
       cat /tmp/entry-carplayd-state >> /tmp/v5_out/poll.txt 2>/dev/null || true
       cat /sys/bus/usb/devices/3-1/bConfigurationValue >> /tmp/v5_out/poll.txt 2>/dev/null || true
       ip -6 addr show dev carplay0 >> /tmp/v5_out/poll.txt 2>/dev/null || true
       sleep 5
       i=$((i + 1))
     done
     dmesg > /tmp/v5_out/dmesg.txt
   '
   ```
   During the 240 s capture window:
   - Plug the unlocked iPhone into center console port `3-1` with a data cable.
   - Select **Media -> Start Apple CarPlay** on iDrive.
   - Watch iDrive show `"Apple CarPlay: Trust iPhone"` / `"Tap Trust on your iPhone"`, and tap **Trust** (enter passcode if prompted) on the iPhone.
   - Expected `/tmp/entry-carplay-service.log` progression (see [docs/WIRED_USBMUX.md](WIRED_USBMUX.md)):
     1. `switched Apple USB configuration 2 -> 6` (kernel `snd-usb-audio`/`usbhid` detached cleanly; `did not claim interface` absent in `dmesg`).
     2. `[wired-mux] USBMUX v2 ready; connecting to lockdownd:62078`.
     3. `[wired-mux] iPhone requires 'Trust This Computer' confirmation` -> `/tmp/entry-carplayd-state` switches to `trust_iphone`.
     4. After tapping Trust: `[wired-mux] saved Lockdown pairing record for <UDID>` -> `/var/local/data/CarPlay/lockdown_pairings.bin` (`0600`) -> reused on subsequent plugs.
     5. `[wired-mux] Lockdown StartSession ok (EnableSessionSSL=...)` -> `[wired-mux] Lockdown started com.apple.carkit.service on port <N> (EnableServiceSSL=...)` -> `[wired-mux] carkit ... CarPlay iAP2 pipe ready`.
     6. `onIap2Ready()` -> `wired NCM/TAP ready on carplay0` -> MFi challenge/auth ok -> `0x4300`/`0x4301` -> `carplay0` link-local `fe80::/64` -> `connected`.
   - If failing, inspect `/tmp/entry-carplay-service.log` for `Lockdown crypto unavailable`, `Lockdown TLS handshake failed` / `carkit TLS handshake failed`, `PairingDialogResponsePending` timeout (`60s`), `UserDeniedPairing`, or `PasswordProtected`. Backoff retries (`1s -> 2s -> 4s -> 8s -> 16s -> 30s`) stop after 8 attempts with `usb_error` (`"Apple CarPlay: USB Error"` / `"USB failed - restart CarPlay"`).
6. **Pull logs back to your laptop:**
   ```sh
   scp root@169.254.1.0:/tmp/entry-carplay-service.log .
   scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
   scp -r root@169.254.1.0:/tmp/v5_out .
   ssh root@169.254.1.0 'ls -la /var/local/data/CarPlay/lockdown_pairings.bin /tmp/entry-carplayd-state /tmp/entry-carplayd-ddp-needs-reboot 2>/dev/null || true'
   ```
7. **Revert `carplay.conf` from backup and `systemctl reboot` (restores safe defaults and BT audio / `DDPServer`):**
   ```sh
   ssh root@169.254.1.0 '
     touch /var/local/data/CarPlay/killswitch
     touch /tmp/entry-carplay-service/STOP
     mv /var/local/data/CarPlay/carplay.conf.bak /var/local/data/CarPlay/carplay.conf
     rm -f /var/local/data/CarPlay/killswitch
     systemctl reboot
   '
   ```
   To uninstall completely (keeping or removing pairing data):
   ```sh
   sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run
   sh /var/local/data/CarPlay/.install-backup/uninstall.sh
   systemctl reboot
   ```

### 13. Visit 5 Findings & Visit 6 Checklist — Kernel Configuration Revert, USBMUX Accounting & CPU
Visit 5 (`2026-11-22 visit 5`, same car, kernel `3.12.25-FR21.0`, iPhone `05ac:12a8` on port `3-1`).

**What worked:** `ddp_handoff=1` (DDPServer stopped, `/dev/i2c-0` free), MFi CP read at `0x10` (`dev=0x05`), the `0xc0/0x52` mode switch (4 configs on `003/002` -> 6 configs on `003/003`), and the new backoff (`1/2/4/8/16/30/30 s`, gave up after 8 attempts with `usb_error`).

**Symptom:** every attempt logged `usb: switched Apple USB configuration 2 -> 6`, followed within milliseconds by `USBDEVFS_CLAIMINTERFACE(3)` = `ENOENT`, or (when the claim succeeded) CDC-NCM class requests to interface 3 = `ENOENT` plus dmesg `usbfs: process ... did not claim interface 3 before use`, or `USBDEVFS_SUBMITURB(ep=0x04)` = `ENOENT`. `/sys/bus/usb/devices/3-1/bConfigurationValue` read `2` with only `3-1:2.0..2.2` present in every ~7 s watch sample and in the final snapshot; devnum stayed `3` after the mode-switch re-enumeration (no further disconnect/reset in dmesg).

**Root cause (corrected):** the kernel *did* apply configuration 6, and then something re-selected configuration 2 through the kernel shortly afterwards. Our verification asked the device (`GET_CONFIGURATION` control transfer) right after the ioctl, which was true at that instant, and never looked at the kernel's view or checked that the value stayed. The evidence:
1. *The ioctl itself succeeded.* `PosixUsbDevfs::setConfiguration()` logs every `USBDEVFS_SETCONFIGURATION` failure with errno; none was logged. dmesg has no `usbfs: interface N claimed by ... while 'carplayd' sets config #6` line, so this was not the Linux 3.12 `proc_setconfig()` `-EBUSY` path. We release our own claims before the ioctl, interfaces 2.0/2.1 had no driver, and no `detaching kernel driver` line was logged.
2. *We never send SET_CONFIGURATION as a raw control transfer.* The only raw control requests are `GET_CONFIGURATION` (`0x80/0x08`), `GET_DESCRIPTOR(string)`, Apple vendor `0xc0/0x52` and `0xc0/0x45`, and CDC-NCM class requests. Configuration changes go only through `USBDEVFS_SETCONFIGURATION` (`usb_set_configuration()` in the kernel), so we cannot desync device and kernel.
3. *Configuration 6 was live for a short time.* In several attempts `CLAIMINTERFACE(3)` succeeded, and interface 3 does not exist in configuration 2. Two attempts even completed the USBMUX VERSION exchange over `ep 0x04`/`0x85`, which exist only in configs 3–6: `wired-mux` only reports "ready" after it parses a VERSION reply from a completed Bulk IN URB. The next operation then hit `ENOENT`: the interface had been unregistered, and our usbfs claim was dropped with it.
4. *The revert went through the kernel.* At the start of each retry the device again answered `2` to `GET_CONFIGURATION`, although nothing reset or re-enumerated it. So some agent issued SET_CONFIGURATION(2). sysfs also read `2`, which rules out a raw control transfer from another process (that would have left sysfs at `6`). The revert also happened while our usbfs claim on interface 3 was held. That bypasses `proc_setconfig()`'s claim check, so it was not another process's `USBDEVFS_SETCONFIGURATION` (that would get `EBUSY`). The remaining candidates are a write to sysfs `bConfigurationValue` (udev rule or daemon) or an in-kernel path. The BMW `use iap configuration` quirk, printed at every enumeration, could call `usb_set_configuration()` / `usb_driver_set_configuration()`.
5. *Prime suspects (not yet proven):* the BMW kernel quirk itself; `vmostAuxInUSB` (BMW AUX/iAP USB media daemon, alive the whole visit, known since Visit 2 to react to iPhone plug events); a udev rule. The sysfs fallback added below goes through the same `usb_set_configuration()`, so it will most likely be reverted too. Its job on Visit 6 is to prove or disprove that.
6. *Reference behaviour:* DiPlay (Android) also verifies via a raw `GET_CONFIGURATION` (`IphoneUsbHost.kt`), which is fine on Android because nothing reverts the choice. libusb's Linux backend reports the active configuration from sysfs `bConfigurationValue` (the kernel's view), and usbmuxd uses libusb's get/set configuration. We now follow the kernel-view semantics.

**Fixes in this build:**
- `UsbHost::switchConfiguration()` now verifies against the **kernel view**: sysfs `bConfigurationValue` plus every `<port>:<cfg>.<if>` interface directory of the target configuration. It waits up to `config_verify_timeout_ms=500` for the target to appear, then requires it to stay for `usb_config_stable_ms` (default `750`, conf key, `0..5000`). Mismatches log one line with the ioctl result, both values and the interface list, e.g. `USBDEVFS_SETCONFIGURATION(6) rc=0 errno=0 but kernel view reverted (N ms after the ioctl): sysfs bConfigurationValue=2 (expected 6) interfaces=[3-1:2.0,...]; device GET_CONFIGURATION=6`. A revert also logs `... was reverted to 2 by another agent ...` and the other processes holding `/dev/bus/usb/003/NNN` open. A device/kernel disagreement before the switch is logged and the kernel view wins: no false "already active".
- **Sysfs fallback** (`usb_sysfs_config_fallback`, default `1`). If the ioctl did not stick, carplayd writes the target to `<sysfs>/bConfigurationValue`. Preconditions: root, a valid port name directly under `/sys/bus/usb/devices`, and sysfs `idVendor/idProduct/busnum/devnum` equal to the open Apple device. It then waits up to `1500 ms` (25 ms `poll()` steps, never a busy loop) for `3-1:6.*` and applies the same stability check. Every step is logged (`sysfs fallback: writing 6 ...`, `write accepted; waiting ...`, `kernel bConfigurationValue=6 ...` or `kernel view reverted/not-applied ...`). On failure the bridge reports `USB SET_CONFIGURATION(6) not applied by the kernel ...` and the normal backoff applies.
- After the switch, any `ENOENT` from claim, interface/endpoint control or URB submit re-reads sysfs and logs `... failed with ENOENT: kernel configuration is now 2 (expected 6; ...)`. That catches reverts that happen after the stability window.
- **USBMUX/Lockdown accounting:** the Visit 5 "ready" lines were genuine: the session only reaches ready after parsing a VERSION reply from completed Bulk IN data. This is now enforced explicitly (ready with 0 Bulk IN bytes fails the session) and logged with byte counts: `USBMUX -> VERSION request v2 (20 bytes queued ...)`, `USBMUX -> Bulk OUT completed N bytes ...`, `USBMUX <- Bulk IN N bytes in state MUX_HANDSHAKE ...`, `USBMUX <- VERSION reply v2 after N Bulk IN bytes (Bulk OUT completed X of Y queued bytes)`, `USBMUX TCP connected ...`, `lockdown -> <Request> (N bytes, plaintext|TLS)`, `lockdown <- N plaintext bytes ...`.
- **Scheduling:** carplayd never requests RT scheduling. Its wakeups are reactor timers (iAP2 tick 50 ms, daemon tick 100 ms, USB hotplug scan 500 ms, DDP handoff poll only during handoff) and `poll()` timeouts of 50–100 ms in the touch/knob/control threads. carplayd is started by `posix_spawn` from an HmiMain3D thread, though, and Linux children inherit that thread's policy. carplayd now logs `daemon: scheduling: inherited <policy> prio=.. nice=.. cgroup=..` at startup and drops `SCHED_FIFO/RR` to `SCHED_OTHER` before any thread exists.

**Unexpected reboot (~11:42:27 UTC, ~70 s after the capture ended; new ResetMgr CoreDump slot `17`) — assessment:**
- The 63 `RT throttling activated` lines span uptime ~360.8–375.4 s and name three different BMW cgroups (`cgSystem`, `cgUserThree`, `cgInteraction`). That points to system-wide RT load rather than one task. They stopped ~265 s before the reboot.
- During and after that window carplayd was sleeping between wired retries and then idle in `usb_error` (hotplug scan + 50/100 ms ticks). The code has no RT calls and no busy loop on these paths. The single `State: R` in the final snapshot is one sample, not a CPU measurement.
- The captured dmesg shows no oops/panic/watchdog line before the capture ended, and the next boot's logs were not taken. systemd arms the OMAP hardware watchdog with 36 s. A CoreDump slot means ResetManager recorded a process crash or reset reason; which process is unknown.
- **Conclusion:** there is no evidence that carplayd caused the reboot, and with the code paths involved it is implausible but not excluded. The open question is whether carplayd inherited an RT policy from HmiMain3D. The new startup log line answers that, and the reset closes it either way. Visit 6 must read the slot-17 metadata (read-only listing, see below).

**Visit 6 Checklist (English):**
1. **Read-only pre-check before installing anything** (prints the kernel's view of the iPhone; run with the iPhone plugged in, before and after starting CarPlay):
   ```sh
   ssh root@169.254.1.0 '
     d=/sys/bus/usb/devices/3-1
     for f in idVendor idProduct busnum devnum bNumConfigurations bConfigurationValue; do
       printf "%s=%s\n" "$f" "$(cat $d/$f 2>/dev/null)"
     done
     for i in $d/3-1:*; do
       [ -e "$i" ] || continue
       drv=$(readlink "$i/driver" 2>/dev/null)
       printf "%s class=%s alt=%s driver=%s\n" "${i##*/}" "$(cat $i/bInterfaceClass 2>/dev/null)" \
         "$(cat $i/bAlternateSetting 2>/dev/null)" "${drv##*/}"
     done
   '
   ```
2. **Identify the reverting agent (read-only):**
   ```sh
   ssh root@169.254.1.0 '
     grep -rln "bConfigurationValue" /etc/udev /lib/udev /usr/lib/udev 2>/dev/null
     grep -rn "05ac\|bConfigurationValue" /etc/udev/rules.d /lib/udev/rules.d 2>/dev/null | head -40
     for p in $(pidof vmostAuxInUSB); do
       echo "pid $p: $(tr "\0" " " < /proc/$p/cmdline)"
       grep -c bConfigurationValue /proc/$p/exe
       ls -l /proc/$p/fd 2>/dev/null | grep -i "usb\|sys" | head
     done
     command -v udevadm && udevadm --version
     ls -la /var/local/data/ResetMgr/CoreDump/ /var/local/data/ResetMgr/CoreDump/17 2>/dev/null
   '
   ```
   If `udevadm` exists, keep `udevadm monitor --kernel --udev --property` running in a second SSH session during step 4. Its output shows who writes the configuration and when.
3. **Install the visit-6 build** exactly as in the Visit 5 runbook (section 12, steps 1–4). Add to `carplay.conf`: `usb_sysfs_config_fallback=1` and `usb_config_stable_ms=1500` (a wider revert detector; worst case the reactor thread waits ≤ ~5 s, poll()-based, only while switching configurations; ~3.5 s with the default 750).
4. **20 Hz read-only sysfs poll for 60 s while plugging the iPhone and starting CarPlay** (BusyBox `usleep`; ~1200 lines):
   ```sh
   ssh root@169.254.1.0 '
     i=0
     while [ "$i" -lt 1200 ]; do
       printf "%s cfg=%s %s\n" "$(cut -d" " -f1 /proc/uptime)" \
         "$(cat /sys/bus/usb/devices/3-1/bConfigurationValue 2>/dev/null)" \
         "$(ls -d /sys/bus/usb/devices/3-1/3-1:* 2>/dev/null | sed "s#.*/##" | tr "\n" " ")"
       usleep 50000 2>/dev/null || sleep 1
       i=$((i + 1))
     done > /tmp/v6_cfgpoll.txt
   '
   ```
5. **Read the new log lines (decision tree)** in `/tmp/entry-carplay-service.log`:
   - `daemon: scheduling: inherited SCHED_OTHER ...` means the RT hypothesis is dead. `inherited SCHED_FIFO/SCHED_RR ... -> reset to SCHED_OTHER` means carplayd *was* RT on Visit 5 and is fixed now.
   - `switched Apple USB configuration 2 -> 6 (ioctl rc=0; kernel sysfs bConfigurationValue=6 interfaces=[3-1:6.0..6.6] stable for 1500 ms ...)` followed by USBMUX/Lockdown progress means the revert was transient or tied to timing. Continue with the Trust flow from section 12 step 5.
   - `... kernel view reverted (N ms after the ioctl) ...` + `... reverted to 2 by another agent ...` + `other processes holding ... open: <pid:comm>` means the agent is active. Note N and compare with `/tmp/v6_cfgpoll.txt` and `udevadm monitor`. Then look at the `sysfs fallback:` lines: if the fallback is reverted too, the agent overrides any userspace selection and the next step is to find and neutralise it (udev rule / `vmostAuxInUSB` / kernel quirk). Do **not** kill BMW processes on this visit.
   - `... kernel view not-applied ...` means the ioctl really had no kernel effect (kernel patch). The `sysfs fallback:` result decides whether sysfs works where the ioctl does not.
   - `... failed with ENOENT: kernel configuration is now 2 (expected 6 ...)` means the revert happened after the stability window. Record the delay.
   - USBMUX: `USBMUX <- VERSION reply v2 after N Bulk IN bytes (Bulk OUT completed X of Y ...)` must appear before `USBMUX v2 ready`. Every `lockdown ->` request should be answered by `lockdown <- N plaintext bytes`.
6. **CPU / reboot watch** (read-only, once per minute during the session): `top -b -n 1 | head -15`, `dmesg | grep -c "RT throttling"`, `cat /proc/loadavg`, plus `grep -i "Cpus_allowed\|voluntary" /proc/$(pidof carplayd)/status`. If the head unit reboots unexpectedly again, run the step 2 `ls -la` of `/var/local/data/ResetMgr/CoreDump/` first after it is back.
7. **Pull logs and revert** exactly as in section 12, steps 6–7. Also pull `/tmp/v6_cfgpoll.txt` and the `udevadm monitor` output.

### 14. Visit 6 Preparation — Static Findings on the Revert Agent & Runbook
Supersedes the §13 checklist steps 2 and 4 (the ad-hoc grep and the 20 Hz loop are now `scripts/probe/usb_revert_probe.sh`). Main goal of Visit 6: identify **what** switches the iPhone from configuration 6 back to 2.

**Static findings (offline, from the extracted `202402191339` firmware tree; nothing proprietary is copied here beyond identifiers):**
1. **The kernel quirk is a build option.** The kernel's embedded config (IKCONFIG inside the `configs.ko` module) has `CONFIG_USB_IAP_CONFIGURATION=y`, plus `CONFIG_USB_OTG=y`, `CONFIG_USB_OTG_WHITELIST=y` and `CONFIG_USB_PET_NORESPONSE_DETECT=y`. `USB_IAP_CONFIGURATION` and `USB_PET_NORESPONSE_DETECT` are not mainline options. They are supplier patches to usbcore. `usbcore` is built in (`modules.builtin`), so the code and the `use iap configuration` string are only in the zImage, which is not in the extracted tree. Its exact behaviour cannot be read statically. `CONFIG_USB_NET_CDC_NCM` and `CONFIG_USB_CONFIGFS` are not set, which matches §12.
2. **Weak evidence against the quirk's enumeration path:** in Visit 5, `use iap configuration` appears only once per enumeration (devnum 2 and devnum 3). The revert itself printed nothing, and there was no reset and no devnum change. If the quirk reverted through the same code that prints the line, a second print would be expected at the revert. An in-kernel revert through another path (for example the OTG whitelist or PET code) is not excluded.
3. **udev:** the 19 rule files under `/lib/udev/rules.d` (systemd-udevd 206) contain no rule that writes `bConfigurationValue`. The only Apple (`05ac`) matches are udisks presentation rules for an SD reader and iPods (`ENV{...}` only). `/etc/udev/rules.d` is not part of the extracted tree. Visit 6 must read it on the car (the probe does).
4. **No other userspace writer in the extracted tree:** apart from `libusb-1.0.so.0.1.0` (which *reads* sysfs `bConfigurationValue` to report the active config), only the gadget module `libcomposite.ko` contains the string. `vmostAuxInUSB`, the `libauxin-*.so` libraries and the Cinemo plugins live under `/opt/app/usr/MediaPlayer` and `/usr/local/lib/cinemo`. Those trees are not in the extracted tree (the `/usr/local/lib/libauxin-*` symlinks dangle), so their strings are checked on the car by the probe.
5. **`vmostAuxInUSB` profile (from the Visit 1–5 logs):** started by `vmostAuxInUSB12.service` as `/usr/local/bin/vmostAuxInUSB -i 12` (`Type=notify`, `WatchdogSec=75`, `KillMode=none`). It runs as **`User=auxusb`** (group `mplayer`), not root, and loads the Cinemo media framework (`CINEMO_PLUGIN_INIT=/usr/local/lib/cinemo/cinemo`). It writes `/tmp/Mediaplayer/<pid>_USBC_*.txt` traces. The `vmostAuxInUSB13/15` instances fail to start. Consequences:
   - As non-root it cannot write sysfs `bConfigurationValue` (root-only, mode 0644) unless a udev rule changed the mode. It can only change configurations through usbfs, if `/dev/bus/usb/003/*` is accessible to `auxusb`/`mplayer` (the probe records the node modes).
   - A usbfs `USBDEVFS_SETCONFIGURATION` from another process returns `EBUSY` while carplayd holds a claim on that configuration, but it succeeds in the gap between our ioctl and our first claim. Several Visit 5 attempts lost the configuration right after the claim, so that gap is a candidate. A Cinemo iAP2 transport that sees "its" iAP interfaces vanish and re-selects configuration 2 fits the symptom.
   - **Leading hypothesis:** the Cinemo/`vmostAuxInUSB` USB stack re-selects configuration 2. The supplier kernel patch is the second candidate. Visit 6 decides between them.
6. **What the Visit 6 data will show:**
   - The probe's holder snapshot at the moment of the change names who has `/dev/bus/usb/003/NNN` open (`pid:comm`).
   - `udevadm monitor` timestamps the kernel `change`/`remove`/`add` uevents for `3-1:6.*` and `3-1:2.*`.
   - The `mediaplayer_usbc.txt` traces show whether `vmostAuxInUSB` acted at the same moment.
   - carplayd's `issuing USBDEVFS_SETCONFIGURATION(6)` line gives the start of the race.
   - A revert that also hits the root-only sysfs fallback write and shows no userspace holder points to the kernel.

**Log correlation (new in this build):** every carplayd log line now starts with `<CLOCK_MONOTONIC seconds>.<µs> <UTC wall time>Z`, for example `307.400123 2026-11-22T11:36:53.123Z [I] usb: issuing USBDEVFS_SETCONFIGURATION(6) on /dev/bus/usb/003/003 (active 2)`. dmesg uses the same kernel clock base. The probe's `samples.txt` uses `/proc/uptime`, which equals `CLOCK_MONOTONIC` on the head unit (it never suspends while running). So `sort -n service_usb.txt samples.txt` gives one timeline. `SYNC` lines and `clock.txt` pair uptime with wall time.

**`usb_revert_probe.sh`** (read-only, POSIX/BusyBox; writes only `/tmp/usb-revert-<ts>/` + `.tar.gz`; runtime ≤ `--duration` (max 300 s) + ~5 s; stops its own `udevadm monitor` child with SIGTERM, never SIGKILL; never signals other processes):
- `static.txt`:
  - udev rules matching `05ac|apple|iap|bConfigurationValue` in `/etc|/lib|/usr/lib|/run` rules.d
  - `udevadm` version and `usbcore` parameters
  - kernel config, only if `/proc/config.gz` already exists (the probe never loads modules)
  - Apple sysfs devices and their interfaces
  - `vmostAuxIn*`/udevd/DDPServer/CARPLAY processes: cmdline, status, usb fds, mapped libraries, executable string hit counts
  - Cinemo usb/iap plugin string hit counts
  - `/dev/bus/usb` node modes
  - `vmostAux*` unit `ExecStart/User/After` lines
  - current usb-node holders
  - dmesg `use iap` lines
  - **ResetMgr CoreDump slot metadata** (`ls -la` of `/var/local/data/ResetMgr/CoreDump/` and each slot directory; file contents are never read)
- Capture files:
  - `samples.txt`: `<uptime> cfg=… dev=bus/dev port=… if=[…]` every 100 ms, with `FIRST`/`CHANGE` markers
  - `holders.txt`: holders at every change and once per second
  - `udev_monitor.txt`
  - `dmesg_before.txt` / `dmesg_after.txt` (never `dmesg -c`)
  - `service_usb.txt`
  - `mediaplayer_usbc.txt`
  - `clock.txt` and `SUMMARY.txt`
- Stop early with Ctrl-C (foreground) or `touch /tmp/usb_revert_probe.stop`.
- `car_visit.sh` always runs the static part (`usb_revert/static.txt`, SUMMARY rows `R.1–R.4`). `car_visit.sh --usb-revert SECS` adds the capture window.

**Visit 6 Runbook (English):**
1. **Read-only pre-checks (nothing installed yet; iPhone unplugged, then plugged in without starting CarPlay):**
   ```sh
   tar -xzf carplay-visit.tar.gz
   scp -r carplay-visit/install-root carplay-visit/deploy carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage
   ssh root@169.254.1.0 '
     cat /etc/version; uname -r; grep " / " /proc/mounts
     sh /tmp/carplay-stage/probe/usb_revert_probe.sh --static-only --out-dir /tmp/v6_static_unplugged
   '
   # plug the iPhone (do not start CarPlay), wait 10 s:
   ssh root@169.254.1.0 'sh /tmp/carplay-stage/probe/usb_revert_probe.sh --static-only --out-dir /tmp/v6_static_plugged'
   ssh root@169.254.1.0 'ls -la /var/local/data/ResetMgr/CoreDump/; for s in /var/local/data/ResetMgr/CoreDump/*/; do ls -la "$s"; done'
   ```
   The last line is the CoreDump slot metadata only (names, sizes, mtimes); also in `static.txt`. Check slot `17` from Visit 5 and any newer slot. Pull the static results now, before any reboot: `scp -r root@169.254.1.0:/tmp/v6_static_unplugged root@169.254.1.0:/tmp/v6_static_plugged .`. Unplug the iPhone again.
2. **Uninstall the previous build, then install the visit-6 build (dry-run first), then reboot.** Same commands as §12 steps 2–3:
   ```sh
   ssh root@169.254.1.0 '
     if [ -x /var/local/data/CarPlay/.install-backup/uninstall.sh ]; then
       sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run &&
       sh /var/local/data/CarPlay/.install-backup/uninstall.sh
     fi
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run &&
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe &&
     touch /var/local/data/CarPlay/maintenance &&
     systemctl reboot
   '
   ```
   Wait ~3 minutes. If `/tmp/carplay-stage/probe` is gone after the reboot, copy it again: `ssh root@169.254.1.0 'mkdir -p /tmp/carplay-stage' && scp -r carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage/`.
3. **Back up `carplay.conf`, then enable wired + MFi + DDP handoff + sysfs fallback:**
   ```sh
   ssh root@169.254.1.0 '
     grep " / " /proc/mounts &&
     cp -p /var/local/data/CarPlay/carplay.conf /var/local/data/CarPlay/carplay.conf.bak &&
     cat <<'\''EOF'\'' > /var/local/data/CarPlay/carplay.conf
   enabled=1
   wireless=0
   wired=1
   detach_usbfs_driver=0
   ddp_handoff=1
   ddp_restore=reboot_prompt
   mfi_i2c=/dev/i2c-0:0x10
   usb_sysfs_config_fallback=1
   crash_guard_max=3
   crash_guard_window_sec=120
   crash_guard_stable_sec=120
   EOF
     cat /var/local/data/CarPlay/carplay.conf
   '
   ```
   `usb_config_stable_ms` stays at its default `750`.
4. **Start the revert probe (SSH session A, foreground, 240 s covers the full 8-attempt backoff):**
   ```sh
   ssh root@169.254.1.0 'sh /tmp/carplay-stage/probe/usb_revert_probe.sh --duration 240 --out-dir /tmp/v6_revert'
   ```
5. **Within the first ~20 s of the window, plug the iPhone (port `3-1`), select Media -> Start Apple CarPlay, tap Trust if asked.** Optional session B, read-only: `ssh root@169.254.1.0 'tail -f /tmp/entry-carplay-service.log'`.
6. **Stop.** Let the window run out, or end it early once `usb_error` or `connected` shows: `ssh root@169.254.1.0 'touch /tmp/usb_revert_probe.stop'` (or Ctrl-C in session A). The probe prints `wrote /tmp/v6_revert.tar.gz`.
7. **Pull everything:**
   ```sh
   scp root@169.254.1.0:/tmp/v6_revert.tar.gz .
   scp root@169.254.1.0:/tmp/entry-carplay-service.log root@169.254.1.0:/var/local/data/CarPlay/app.log .
   ```
8. **Revert `carplay.conf` and reboot** (§12 step 7):
   ```sh
   ssh root@169.254.1.0 '
     touch /var/local/data/CarPlay/killswitch
     touch /tmp/entry-carplay-service/STOP
     mv /var/local/data/CarPlay/carplay.conf.bak /var/local/data/CarPlay/carplay.conf
     rm -f /var/local/data/CarPlay/killswitch
     systemctl reboot
   '
   ```
   After the reboot, run the step-1 CoreDump listing once more and note any new slot.

**Reading the result:** in `v6_revert/SUMMARY.txt` take the uptime of the `CHANGE cfg=2` line. Find the carplayd `issuing USBDEVFS_SETCONFIGURATION(6)` / `kernel view reverted (N ms after the ioctl)` lines with the same monotonic seconds. Look up the `holders at change #N` block, the `udev_monitor.txt` events within ±200 ms and the `mediaplayer_usbc.txt` entries at that time. Do **not** stop or kill BMW processes on this visit.

### 15. Visit 6 Findings & Visit 7 Runbook — udev Configuration Hold

Visit 6 (`2026-11-22 visit 6`, same `HU_ENTRYNAV2`, `/etc/version` `202402191339`, kernel `3.12.25-FR21.0`, iPhone `05ac:12a8` on `3-1`) identified the reverting agent with `usb_revert_probe.sh`. Full udev analysis and semantics are in [docs/UDEV_USBCFG_HOLD.md](UDEV_USBCFG_HOLD.md).

**Visit 6 findings:**
- **Root cause confirmed:** BMW's `/etc/udev/rules.d/99-ipod.rules` line 18 matches every `usb` uevent of an Apple `05ac:12[0-9a][0-9a-f]` device with `ATTRS{bConfigurationValue}!="2"` and runs `/bin/bash -c 'echo 2 > /sys/bus/usb/devices/%b/bConfigurationValue'`. Every `USBDEVFS_SETCONFIGURATION(6)` (and every sysfs fallback write) emits `add 3-1:6.*` interface uevents whose parent has `bConfigurationValue == 6`, so `systemd-udevd` (version 206) immediately runs `echo 2` and reverts the device within ~43–50 ms.
- **Re-add storm:** across the 120 s capture window this produced 13 device re-enumerations, 652 interface `add` and 649 `remove` uevents (~100 configuration re-selections), driving load average to `7.40`. `vmostAuxInUSB` and the kernel `use iap configuration` quirk were cleared of causing the active revert.
- **udev 206 override design:** on `systemd-udevd` 206, `RUN:=` is **not** final (it clears the `RUN` list just like `RUN=`, so a `98-*.rules` file cannot stop `99-ipod.rules`). Therefore `scripts/deploy/99-ipod_entrycarplay-usbcfg.rules` is installed to `/etc/udev/rules.d/` (sorting directly after `99-ipod.rules` in `strcmp` order, before `99-security.rules`) and replaces `RUN` with a no-op `/bin/bash -c 'exit 0'` **only** when `/run/entry-carplayd-usbcfg-hold` exists (`TEST=="/run/entry-carplayd-usbcfg-hold"`). BMW's `99-ipod.rules` is never modified; without the flag file, behaviour is identical to BMW's stock unit.
- **Daemon & installer changes:**
  - `carplayd` (`UsbConfigHold`) atomically creates `/run/entry-carplayd-usbcfg-hold` right before `switchConfiguration()` only when `wired` is enabled (`usb_cfg_hold=1`, default), removes it on wired session end / give-up / daemon exit / startup stale check, and logs create/remove with timestamps (`usbcfg-hold`). `entry_carplay_app` and `entry-carplay.service` (`ExecStopPost`) also clean up the flag on daemon death. `carplayd --compat` reports `udev_usbcfg` (`@warn` if the override rule is missing when wired is wanted or `usb_cfg_hold=0`).
  - `usb_sysfs_config_fallback` now defaults to **`0`** (the root sysfs fallback fed the Visit 6 re-add storm).
  - `scripts/probe/usb_revert_probe.sh` fixes: `holders_scan` now passes fd symlink globs directly to `ls -l` (BusyBox `ls -l /proc/*/fd` dropped/shifted pid headers during the bash-spawn storm when carplayd held `/dev/bus/usb/003/106`), `mediaplayer_usbc.txt` widens its glob to USB/iAP/DDPS/CarPlay traces, `samples.txt` logs `hold=0|1`, and `static.txt` reports rule/flag status.
- **CoreDump note:** Visit 5's slot `17` contains `/var/local/data/ResetMgr/CoreDump/17/core.HmiMain3D.243.gz` (`38,842,859` bytes, ~37.0 MiB, `Nov 22 12:19`) plus `Coredump_info` (`40` bytes). Visit 6 also showed slots `18` and `19`.

**Visit 7 Runbook (English):**
1. **Pre-checks (read-only; check free space on laptop/Mac and head unit first):**
   ```sh
   df -h .
   tar -xzf carplay-visit.tar.gz
   scp -r carplay-visit/install-root carplay-visit/deploy carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage
   ssh root@169.254.1.0 '
     cat /etc/version; uname -r; grep " / " /proc/mounts
     df -h /var/local /tmp /run
     ls -la /etc/udev/rules.d/99-ipod* /run/entry-carplayd-usbcfg-hold 2>/dev/null || true
     ls -la /var/local/data/ResetMgr/CoreDump/ /var/local/data/ResetMgr/CoreDump/17/ 2>/dev/null || true
     sh /tmp/carplay-stage/probe/usb_revert_probe.sh --static-only --out-dir /tmp/v7_static_pre
   '
   ```
2. **Uninstall the previous build (dry-run first, then real uninstall):**
   ```sh
   ssh root@169.254.1.0 '
     if [ -x /var/local/data/CarPlay/.install-backup/uninstall.sh ]; then
       sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run &&
       sh /var/local/data/CarPlay/.install-backup/uninstall.sh
     fi
   '
   ```
3. **Install the Visit 7 build (dry-run first — verify `99-ipod_entrycarplay-usbcfg.rules` is listed — then real install) and reboot:**
   ```sh
   ssh root@169.254.1.0 '
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run &&
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe &&
     touch /var/local/data/CarPlay/maintenance &&
     systemctl reboot
   '
   ```
   Wait ~3 minutes for full reboot. After reboot, re-upload `probe` if `/tmp/carplay-stage/probe` was cleared:
   ```sh
   ssh root@169.254.1.0 'mkdir -p /tmp/carplay-stage' && scp -r carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage/
   ```
4. **After reboot, verify `/` is `ro`, `udevadm` sees the new rule loaded, and `--compat --wired` passes:**
   ```sh
   ssh root@169.254.1.0 '
     grep " / " /proc/mounts
     ls -la /etc/udev/rules.d/99-ipod* /run/entry-carplayd-usbcfg-hold 2>/dev/null || true
     udevadm control --reload-rules
     LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
     XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
     /opt/carplay/carplayd --compat --wired
   '
   ```
   Confirm `@ok|udev_usbcfg|/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules installed ...`. Once the iPhone is plugged in (step 7) or during a quick pre-test plug, you can also inspect `udevadm` rule parsing with `udevadm test --action=add /sys/bus/usb/devices/3-1 2>&1 | grep -E '99-ipod|RUN'` (dry simulation).
5. **Back up `carplay.conf` and enable `wired=1` + `mfi_i2c` + `ddp_handoff=1`:**
   ```sh
   ssh root@169.254.1.0 '
     cp -p /var/local/data/CarPlay/carplay.conf /var/local/data/CarPlay/carplay.conf.bak &&
     cat <<'\''EOF'\'' > /var/local/data/CarPlay/carplay.conf
   enabled=1
   wireless=0
   wired=1
   detach_usbfs_driver=0
   ddp_handoff=1
   ddp_restore=reboot_prompt
   mfi_i2c=/dev/i2c-0:0x10
   usb_cfg_hold=1
   usb_sysfs_config_fallback=0
   crash_guard_max=3
   crash_guard_window_sec=120
   crash_guard_stable_sec=120
   EOF
     cat /var/local/data/CarPlay/carplay.conf
   '
   ```
6. **Start the revert probe for 240 s (SSH session A, foreground):**
   ```sh
   ssh root@169.254.1.0 'sh /tmp/carplay-stage/probe/usb_revert_probe.sh --duration 240 --out-dir /tmp/v7_revert'
   ```
7. **Plug iPhone + Start CarPlay + Trust:**
   - Plug the unlocked iPhone into center console port `3-1` with a data cable.
   - Select **Media -> Start Apple CarPlay** on iDrive.
   - Tap **Trust** on the iPhone if prompted (enter passcode if asked).
   - Optional read-only watch in SSH session B: `ssh root@169.254.1.0 'tail -f /tmp/entry-carplay-service.log'`.
   - Expected: `usbcfg-hold: created hold flag /run/entry-carplayd-usbcfg-hold`, configuration 6 stays stable in sysfs (`cfg=6 hold=1` in `samples.txt`, no `99-ipod.rules` revert), USBMUX/Lockdown + `carplay0` + AirPlay proceed.
8. **Pull Visit 7 logs back to your laptop:**
   ```sh
   scp root@169.254.1.0:/tmp/v7_revert.tar.gz .
   scp root@169.254.1.0:/tmp/entry-carplay-service.log root@169.254.1.0:/var/local/data/CarPlay/app.log .
   ```
9. **Read-only copy of slot 17 core dump to the Mac (private, NEVER into the repository):**
   Check free space on the Mac (`df -h .`) and confirm the file size (~37 MiB / `38,842,859` bytes) first:
   ```sh
   df -h .
   ssh root@169.254.1.0 'ls -la /var/local/data/ResetMgr/CoreDump/17/'
   mkdir -p ~/Private/entrynav2-coredump-slot17
   scp root@169.254.1.0:/var/local/data/ResetMgr/CoreDump/17/core.HmiMain3D.243.gz ~/Private/entrynav2-coredump-slot17/
   ```
   *(Keep this file outside any git working tree; never commit or upload it.)*
10. **Revert `carplay.conf` and reboot (restores safe defaults and `DDPServer` / BT audio):**
    ```sh
    ssh root@169.254.1.0 '
      touch /var/local/data/CarPlay/killswitch
      touch /tmp/entry-carplay-service/STOP
      mv /var/local/data/CarPlay/carplay.conf.bak /var/local/data/CarPlay/carplay.conf
      rm -f /var/local/data/CarPlay/killswitch
      systemctl reboot
    '
    ```
    After reboot, verify `/` is `ro` and `/run/entry-carplayd-usbcfg-hold` is absent.

### 16. Visit 7 Findings, HmiMain3D Core Analysis & Visit 8 Runbook — Wired Firewall Hole

Visit 7 (`2026-11-22 visit 7`, same `HU_ENTRYNAV2`, `/etc/version` `202402191339`, kernel `3.12.25-FR21.0`, iPhone `05ac:12a8` on `3-1`, `wired=1 mfi_i2c=/dev/i2c-0:0x10 ddp_handoff=1`, visit-7 build `42bad15`).

**What worked (first time end to end up to the AirPlay handoff):**
- The udev configuration hold works: with `hold=1` BMW's `99-ipod.rules` no longer writes `2`; configuration 6 stayed up for the whole session (`cfg=6 ... hold=1` in `samples.txt`).
- DDP handoff (`SIGTERM` to DDPServer, `/dev/i2c-0` free) and the MFi coprocessor at `0x10` (`dev=0x05 fw=0x01 proto=2.0`).
- USBMUX -> Lockdown `QueryType/GetValue/SetValue/Pair` -> *Trust This Computer* (tapped, ~4 s) -> pairing record saved -> `StartSession` (TLS) -> `StartService com.apple.carkit.service` -> carkit TLS -> iAP2 identification + MFi authentication -> `0x4300` received -> `0x4301 CarPlayStartSession` sent. The stored pairing record was reused on every later attempt.
- `carplay0` came up with `fe80::809b:deff:fe3a:4eb/64` and our AirPlay server was listening on `[::]:7000` (`/proc/net/tcp6` `0x1B58`, carplayd fd 13).

**Why it stopped — confirmed: the head unit's IPv6 firewall.** In `wired_waiting_airplay`, `carplay0` showed `RX 0 / TX 0` bytes both 0.8 s and 12 s after `0x4301`, and every attempt ended with `wired handoff timeout` after 30 s (retries 5/8 and 6/8). `ip6tables -S` / `-L -v -n`:
- `-P INPUT DROP`, `-P FORWARD DROP`, `-P OUTPUT DROP`; INPUT/OUTPUT only jump to the empty BMW chains `ECALLINPUT/UDPNMINPUT/INPUTFILTER` (`...OUTPUT`) and accept `lo`. Nothing accepts `carplay0`.
- OUTPUT policy counter: **99 packets / 21,753 bytes dropped**. Everything the kernel tried to send on carplay0 (DAD neighbour solicitations, router solicitations, MLD reports, mDNS) died in OUTPUT, which is exactly why the TAP's TX counter stayed at 0 and why the address was still `tentative` 0.8 s after link up.
- The INPUT policy counter was 0 and the TAP RX counter was 0. RX is counted before netfilter, so **the iPhone sent no Ethernet frame at all on CDC-NCM during the 30 s**. The firewall explains our silence; it does not by itself prove why the phone stayed silent. The most likely explanation is that the phone waits for the accessory's link-local traffic (NDP/MLD/mDNS) before it connects to the address and port from `0x4301`; a CDC-NCM receive problem on our side is the alternative. This build logs per-session NCM/TAP counters at teardown (`usb-bridge: session counters ...`) so Visit 8 can tell the two apart (see the decision tree below).
- **IPv4 `iptables`** has the same DROP policies, plus BMW's `CARPLAY.service` accept rules for `wlan0` (DNS, DHCP, mDNS `5353:5354`, `5000:5001`, `7000:7001`, `7010:7011`, `7100`, RTP `16384:16472`, `49152:65535`, ...). That is the precedent for opening ports for CarPlay, but `carplay0` has **no IPv4 address**: wired CarPlay over NCM is IPv6 link-local only. IPv4 rules are therefore not needed (`wired_firewall_ipv4=0` by default, available as an opt-in).

**What wired CarPlay needs on carplay0** (all IPv6 link-local, `fe80::/64` + multicast `ff02::/16`): ICMPv6 NDP (NS/NA, RS/RA, DAD) and MLD; mDNS UDP `5353` to `ff02::fb`; AirPlay/RTSP control TCP `7000` (the port in `0x4301`); then dynamically negotiated ports: the event channel (TCP), screen stream (TCP), main/alt audio RTP (UDP) with its control port, and NTP-style timing (UDP, PT 210/211). Because most ports are ephemeral, the only workable rule is interface-scoped: accept everything in on `-i carplay0` and out on `-o carplay0`. That interface exists only while our TAP is up.

**Is `ip6tables` there?** The unit ran `ip6tables -S` and `ip6tables -L -v -n` during Visit 7. The private sysroot is partial (no `/sbin` or `/usr/sbin`) but has `libxtables.so.12`, the `libip6t_*`/`libxt_*` extensions and the modules `ip6_tables.ko`, `ip6table_filter.ko`, `nf_conntrack_ipv6.ko`. There is no `xt_comment.ko`, so the implementation does not use `-m comment`. BMW's own unit calls `/usr/sbin/iptables`; carplayd looks for `ip6tables` in `/usr/sbin`, `/sbin`, `/usr/bin` (override: `wired_firewall_ip6tables=/abs/path`).

**Other observations:**
- After the first successful session, three attempts logged `USBDEVFS_SETCONFIGURATION(6) ... kernel view reverted ... sysfs bConfigurationValue=0 interfaces=[]`. Those were device re-enumerations (the devnum changed, e.g. `5 -> 6`, `19 -> 20`), not BMW's rule, which writes `2`. The log wording "reverted by another agent" is misleading for value `0`; treat `0` with an empty interface list as "device disconnected/re-enumerated" (cable/phone reset while the user replugged or unlocked it).
- `usb_revert_probe.sh` printed `/sys/bus/usb/devices/3-1/devnum: No such file or directory` when the device vanished between two reads. That is harmless; the redirection order is fixed in this build.
- Timing: Trust prompt to pairing record ~4 s; USBMUX to `0x4301` ~0.6 s with a stored pairing record; handoff timeout 30 s; backoff `1/2/4/8/16/30/30 s` as designed.

**Fix in this build — scoped netfilter hole (`WiredFirewall`, [wired_firewall.hpp](../include/carplay/platform/wired_firewall.hpp)):**
- Two dedicated chains, `ENTRYCARPLAY_IN` (`-i carplay0 -j ACCEPT`) and `ENTRYCARPLAY_OUT` (`-o carplay0 -j ACCEPT`), each reached by **one** jump inserted at position 1 of `INPUT` / `OUTPUT`. BMW chains and policies are never flushed, replaced or changed; only our two chains are ever flushed/deleted, and only our jump rules are inserted/deleted.
- Idempotent setup: `-N` (may fail if the chain exists), `-F`, `-A` of our chain; then `-D INPUT -j ENTRYCARPLAY_IN` repeated until it fails (removes duplicates, bounded to 8) and `-I INPUT 1 -j ENTRYCARPLAY_IN`; same for OUTPUT. Teardown: delete the jumps (repeat until fail), then `-F`/`-X` our chains.
- Lifecycle: opened as soon as the USB bridge starts configuring a wired session (before `carplay0` comes up), closed when the session ends (2 s linger so a retry or re-enumeration does not churn rules), immediately on give-up, and synchronously at daemon exit. Stale rules are removed at carplayd start (before any session), by `carplayd --firewall-cleanup` in the systemd unit's `ExecStopPost`, by the HMI plugin's reaper after an abnormal carplayd exit, and by `uninstall.sh`. Netfilter rules are not persistent, so a reboot also clears them.
- Every command runs through `fork`/`execv` (no shell), stdout/stderr captured, polled by Reactor timers (never blocks the reactor), 3 s per-command timeout -> `SIGTERM` (never `SIGKILL`), bounded retries (2 extra attempts for must-succeed steps, e.g. an xtables lock). Each command line and its `rc` are logged (`firewall: exec ...` / `firewall: rc=N (T ms)`). A failed setup is rolled back and latched until the next session.
- Config: `wired_firewall=1` (default; it only acts when `wired=1`), `wired_firewall_ipv4=0`, `wired_firewall_ip6tables=` (optional absolute path). `carplayd --compat` adds a `firewall` line: `@ok` with the path and the `INPUT/OUTPUT` policies (from a read-only `ip6tables -S`), `@warn` if the binary is missing, the listing fails (not root), or `wired_firewall=0` with `wired=1`, and a note if `ENTRYCARPLAY_*` chains are already present. If `0x4301` is sent while the hole is not open yet, carplayd logs a warning.

**HmiMain3D core dump (Visit 5, CoreDump slot 17, `core.HmiMain3D.243.gz`) — analysed read-only with gdb (multi-arch) against the private sysroot:**
- Signal `SIGABRT` with `si_code = SI_USER` and `si_pid = 266`: the abort was **sent by another process** with `kill()`. It was not raised by HmiMain3D itself (no `abort()`/assert frame) and it was not a fault (no `SIGSEGV`/`SIGBUS`).
- The reported thread (LWP 243, the main thread) was sleeping in `nanosleep()` called from `libhmibase.so` `threadSleep()` with a 1 s timespec, i.e. inside an ordinary wait loop. All 29 threads were blocked in syscalls (`futex` condition waits in `bmw::Looper::run` / `CHmiTimerSource::run`, `poll`/`select` in glib / `COSSocket::select`, `accept`, `read`, `nanosleep`). None was running user code.
- Our plugin `/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay` was mapped (`0x57605000–0x5761a000`), but **no thread's registers or stack contained a return address inside it** (scanned the top 32 KiB of every thread stack and the whole main-thread stack). The same holds for `libEntryAad.so`.
- PID 266 lies in the range of BMW's early-boot supervisors (in other boots `SystemManager`, `NORDataHandler` and `ResetManager --MWD-threshold=10` started at PIDs 269–276). Together with the CoreDump slot being owned by ResetManager, this points to a lifecycle/watchdog supervisor that aborted HmiMain3D on purpose to get a core, e.g. after a heartbeat or shutdown timeout. Which one could not be determined from the core alone.
- **Conclusion:** our plugin was not executing and is not implicated. No code change is needed. Visit 8 should list `/var/local/data/ResetMgr/CoreDump/` before and after the session so any new slot can be correlated with our timeline.

**Visit 8 Runbook (English):** package `carplay-visit.tar.gz` (visit-8 build; check `SHA256SUMS` and `BUILD_INFO.txt` first).
1. **Pre-checks (read-only):**
   ```sh
   df -h .
   tar -xzf carplay-visit.tar.gz && (cd carplay-visit && sha256sum -c SHA256SUMS)
   scp -r carplay-visit/install-root carplay-visit/deploy carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage
   ssh root@169.254.1.0 '
     cat /etc/version; uname -r; grep " / " /proc/mounts; df -h /var/local /tmp /run
     ls -la /etc/udev/rules.d/99-ipod* /run/entry-carplayd-usbcfg-hold 2>/dev/null || true
     ls -la /var/local/data/ResetMgr/CoreDump/ 2>/dev/null
     ls -la /usr/sbin/ip6tables /sbin/ip6tables /usr/bin/ip6tables 2>/dev/null
     ip6tables -S; ip6tables -L -v -n
     iptables -S | head -5
     command -v tcpdump || echo "tcpdump: absent"
   ' > v8_pre.txt
   ```
   Expected: `-P INPUT DROP`, `-P OUTPUT DROP`, no `ENTRYCARPLAY_*` chains.
2. **Uninstall the Visit 7 build (dry-run first):**
   ```sh
   ssh root@169.254.1.0 '
     sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run &&
     sh /var/local/data/CarPlay/.install-backup/uninstall.sh
   '
   ```
3. **Install the Visit 8 build (dry-run first), then reboot:**
   ```sh
   ssh root@169.254.1.0 '
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run &&
     sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe &&
     systemctl reboot
   '
   ```
   Wait ~3 minutes; re-upload `probe/` if `/tmp/carplay-stage` was wiped.
4. **Configure `wired=1` + MFi + DDP handoff and run the compat check:**
   ```sh
   ssh root@169.254.1.0 '
     cp -p /var/local/data/CarPlay/carplay.conf /var/local/data/CarPlay/carplay.conf.bak
     cat > /var/local/data/CarPlay/carplay.conf <<EOF
   enabled=1
   wireless=0
   wired=1
   detach_usbfs_driver=0
   ddp_handoff=1
   ddp_restore=reboot_prompt
   mfi_i2c=/dev/i2c-0:0x10
   usb_cfg_hold=1
   usb_sysfs_config_fallback=0
   wired_firewall=1
   EOF
     LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 \
       /opt/carplay/carplayd --compat --wired | tee /tmp/v8_compat.txt
   '
   ```
   Require `@ok|firewall|ip6tables=/... policy INPUT=DROP OUTPUT=DROP; carplayd inserts ENTRYCARPLAY_IN/ENTRYCARPLAY_OUT ...` and `@ok|udev_usbcfg|...`. If `firewall` is `@warn`, stop and send the line back.
5. **Captures (two SSH sessions, both bounded):**
   - Session A: `ssh root@169.254.1.0 'sh /tmp/carplay-stage/probe/usb_revert_probe.sh --duration 240 --out-dir /tmp/v8_revert'`
   - Session B, only if `tcpdump` exists (bounded by count and time; stop it with Ctrl-C at the latest when the probe ends):
     `ssh root@169.254.1.0 'timeout 240 tcpdump -i carplay0 -n -s 256 -c 5000 -w /tmp/v8_carplay0.pcap'` (without `timeout`: `tcpdump ... -c 5000` and Ctrl-C after 4 minutes). `carplay0` only exists while a session is up, so start it right after `tap: TAP carplay0 up` appears, or simply retry it.
6. **Plug iPhone + Start CarPlay** (Media -> Start Apple CarPlay; tap Trust if prompted). Watch read-only: `ssh root@169.254.1.0 'tail -f /tmp/entry-carplay-service.log'`. Expected sequence: `firewall: opening ACCEPT hole on carplay0` -> `firewall: exec /usr/sbin/ip6tables -I INPUT 1 -j ENTRYCARPLAY_IN` / `rc=0` ... -> `firewall: ACCEPT hole open` **before** `wired 0x4301 CarPlayStartSession sent`, then AirPlay `/info` / pair-verify on TCP 7000.
7. **Mid-session snapshot** (while `wired_waiting_airplay` or the AirPlay session is active):
   ```sh
   ssh root@169.254.1.0 '
     date; cat /tmp/entry-carplayd-state 2>/dev/null
     ip -6 addr show dev carplay0; grep carplay0 /proc/net/dev
     ip6tables -S; ip6tables -L -v -n
     cat /proc/net/tcp6 /proc/net/udp6
   ' > v8_mid.txt
   ```
   Decision tree: (a) `ENTRYCARPLAY_IN/OUT` counters rising and carplay0 RX > 0 means the phone talks; look for AirPlay lines in the log. (b) TX > 0 but RX = 0 means the hole works and the phone is still silent; check `usb-bridge: session counters` (`ncm_rx_ntbs=0` = the phone sends nothing on CDC-NCM; `ncm_rx_ntbs>0` with `tap_write_frames=0` = our NCM decode/TAP path drops frames) and the pcap. (c) `firewall: ... rc=` non-zero or `opening the ACCEPT hole failed` means you should send the log lines back.
8. **Pull logs:**
   ```sh
   scp root@169.254.1.0:/tmp/v8_revert.tar.gz root@169.254.1.0:/tmp/entry-carplay-service.log root@169.254.1.0:/var/local/data/CarPlay/app.log root@169.254.1.0:/tmp/v8_compat.txt .
   scp root@169.254.1.0:/tmp/v8_carplay0.pcap . 2>/dev/null || true
   ```
9. **Stop and verify our rules are gone:** select Stop in the CarPlay menu (or `touch /tmp/entry-carplay-service/STOP`), wait ~5 s, then:
   ```sh
   ssh root@169.254.1.0 '
     pidof carplayd || echo "carplayd stopped"
     ip6tables -S | grep -c ENTRYCARPLAY || true
     ip6tables -S
   ' > v8_post_stop.txt
   ```
   Expect `0` ENTRYCARPLAY lines and the same rule set as in `v8_pre.txt`. If anything is left: `/opt/carplay/carplayd --firewall-cleanup` (bounded, removes only our chains) and save its output.
10. **Uninstall / revert and reboot** (restores DDPServer / BT audio):
    ```sh
    ssh root@169.254.1.0 '
      mv /var/local/data/CarPlay/carplay.conf.bak /var/local/data/CarPlay/carplay.conf
      sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run &&
      sh /var/local/data/CarPlay/.install-backup/uninstall.sh
      ip6tables -S | grep ENTRYCARPLAY || echo "no ENTRYCARPLAY rules"
      ls -la /var/local/data/ResetMgr/CoreDump/
      systemctl reboot
    '
    ```
    After reboot, check that `/` is `ro`, `/run/entry-carplayd-usbcfg-hold` is absent, and `ip6tables -S` matches `v8_pre.txt`.

### 17. Visit 8 Findings & Visit 9 Runbook — CDC-NCM host bring-up

**What worked (Visit 8, 2026-11-22):** the scoped firewall hole (`ENTRYCARPLAY_IN/OUT` created before `0x4301`, removed cleanly; BMW chains identical afterwards), the udev configuration hold, USBMUX → Lockdown (stored pairing record reused) → carkit TLS → iAP2 identification + MFi authentication → `0x4300` → `0x4301`, `carplay0` up. The iPhone also lists **"BMW EntryNav2"** under *Settings → General → CarPlay → My Cars*, so iOS accepted our identification and registered the accessory as a CarPlay car. The blocker is after `0x4301`.

**What failed:** `wired handoff timeout` (or the iPhone dropping off the bus ~17–20 s after `0x4301`). Final counters: `ncm_rx_ntbs=0`, `tap_read_frames=19`, `ncm_tx_ntbs=5`, `ncm_tx_frames=11`, `ncm_out_not_ready_drops=2` (status `-71`).

**Root cause analysis (evidence first):**
1. *The iPhone never opened the CDC-NCM data path.* `ncm_tx_ntbs` counts **submitted** URBs, not completed ones. In the 30 s session on device 17 the bridge submitted 2 NTBs (the `ncm_max_out_urbs_inflight=2` limit) and neither completed: no `CDC-NCM bulk-out became ready` line, no not-ready drop, and 8 more TAP frames stuck in the queue (`tap_read_frames=10` vs `ncm_tx_frames=2`). usbfs URBs have no timeout, so a NAKed Bulk OUT URB just stays pending. The two `-71` (EPROTO) completions arrived in the same millisecond as `USBDEVFS_SUBMITURB(ep=0x85) failed: No such device`, i.e. they are the pending URBs failing while the iPhone left the bus, not a protocol error of ours. No Bulk IN data ever arrived. So the iPhone NAKed the NCM data path in both directions for the whole session, which matches DiPlay's description of an iPhone that has not (yet) started a CarPlay session on that link (`NcmUsbBridge.kt`, `WiredStartAgain.kt`).
2. *Our wired `0x4301` named no interface of the iPhone.* We sent `deviceIdentifier = 02:00:00:00:00:02` (the AirPlay placeholder `deviceID`). DiPlay, which works on real head units, sends the **host MAC of the NCM link** (`deviceIdentifier = ncm.hostMac.macString()`, `CarPlayController.kt`), and for wireless the AP BSSID, i.e. always the accessory's MAC on the CarPlay link. That host MAC is the NCM `iMACAddress` string: in CDC-ECM/NCM it is the address the **host** side uses (Linux `usbnet_get_ethernet_addr()` assigns it to the host's `usb0`; DiPlay `readNcmHostMac()`). Our TAP used a derived MAC (`82:9b:de:3a:04:eb`) and the docs wrongly called the `iMACAddress` "the iPhone's own" address. With two NCM functions in configuration 6 (strings `#0x12` and `#0x15`), an unknown deviceIdentifier gives the iPhone no way to tie the CarPlay session to the link it should open. This is the most likely reason it kept the link NAKed and eventually reset its USB function. *Unproven until Visit 9*; it is the main change of this build.
3. *Spec-order violation in our NCM setup.* We selected data alternate setting 1 first and sent `GET_NTB_PARAMETERS` / `SET_NTB_INPUT_SIZE` afterwards. CDC-NCM 1.0 resets the function on alternate setting 0 and expects the NTB parameter requests (`SET_NTB_FORMAT`, `SET_NTB_INPUT_SIZE`, `SET_MAX_DATAGRAM_SIZE`, `SET_CRC_MODE`) while the data interface is still at alt 0; Linux `cdc_ncm` does alt 0 → `cdc_ncm_init()` → alt 1. DiPlay sends no class requests at all. The iPhone accepted the requests (no error), so this is a secondary suspect.
4. *No notification polling.* Neither the `NETWORK_CONNECTION` nor the `CONNECTION_SPEED_CHANGE` notification on interrupt endpoint `0x87` was ever read. DiPlay and Linux read it; an NCM function may wait for its notification to be taken before raising the link.
5. *Correct function and endpoints.* The raw configuration 6 descriptors from Visit 4 (`iphone_descriptors.bin`) show NCM #1 = control 3 (interrupt `0x87`, `iMACAddress #0x12`, `bmNetworkCapabilities=0x3b`, `wMaxSegmentSize=16014`) + data 4 alt 1 (`0x88`/`0x06`), NCM #2 = control 5 (**no** interrupt endpoint, `#0x15`) + data 6 alt 1 (`0x89`/`0x07`), and Apple Ethernet interface 2 has alt 1/2 with bulk endpoints `0x86`/`0x05`. We used NCM #1 (`ep=0x88`), the same function DiPlay picks (first `02/0d` control). `docs/WIRED_USBMUX.md` §1 had the endpoint table wrong and is corrected.
6. *Minor:* TAP frames read before the bridge reached `Active` (DAD, RS, MLD during the USBMUX handshake) were dropped uncounted, and stale NAKed frames would have been the first ones through an opened link.
7. *Identity:* carplayd logged `storage: created new accessory identity` at start because the runbook's `uninstall.sh` (without `--keep-data`) deletes `identity.bin`, `controllers.bin` and `lockdown_pairings.bin`, so every visit presented a new HAP identity and needed a new *Trust*. The iAP2 identification itself (name `BMW EntryNav2`, serial, MFi certificate) is static. From Visit 9 on, upgrades use `--keep-data`, so the identity and Lockdown pairing record from Visit 8 stay with the "My Cars" entry. The TAP MAC is now the `iMACAddress` the iPhone hands out, so it is stable for this iPhone by construction.

**Fixes in this build:**
- `UsbCarPlayBridge::setupNcm()` follows the spec/Linux order: claim control + data → read `iMACAddress` → `SET_INTERFACE(data, 0)` → `GET_NTB_PARAMETERS` → `SET_NTB_FORMAT(NTB-16)` (only if NTB-32 is offered) → `SET_NTB_INPUT_SIZE` (only if our cap differs from `dwNtbInMaxSize`, as Linux does) → `SET_INTERFACE(data, 1)` → `SET_ETHERNET_PACKET_FILTER` (if capability bit 0) → TAP up. A failed `GET_NTB_PARAMETERS` / `SET_NTB_INPUT_SIZE` is logged and no longer fatal. Conf `wired_ncm_class_requests=0` skips the parameter requests entirely (DiPlay behaviour).
- The TAP uses the `iMACAddress` as its MAC, and the wired `0x4301` `deviceIdentifier` is that MAC (`wired_ncm_device_mac=1`, default; `0` restores the Visit 8 behaviour).
- The NCM interrupt endpoint is polled; every notification is logged (`usb-ncm: NCM notification #N: NETWORK_CONNECTION connected (iface 3, ...)`).
- NCM Bulk IN URBs and notification polling start right after the NCM setup (before USBMUX), and TAP frames are forwarded from that point on.
- While the iPhone NAKs Bulk OUT, exactly one probe URB is in flight, at most 32 TAP frames wait (oldest dropped, `ncm_pre_ready_drops`), and a probe older than 1 s is cancelled (`USBDEVFS_DISCARDURB`) and replaced by the newest frames (`ncm_out_discarded`). The first accepted OUT NTB or received IN NTB logs `usb-ncm: CDC-NCM data path open (...) N ms after NCM setup` and `conn: wired NCM data path opened N ms after 0x4301`.
- DiPlay `WiredStartAgain`: if the link opens after `0x4301` and no AirPlay connection arrives within 2 s, `0x4301` is sent once more (`conn: wired: no AirPlay connection ... repeated 0x4301`).
- Per-step logging: every class request with its rc and returned values, both `SET_INTERFACE` calls, the iMACAddress, the host MAC, a `usb-ncm: NCM link closed (iPhone NAKs the data path) (periodic, ...)` status line every 5 s (max 12 per session) with per-endpoint URB counts, and a final `NCM link ... (session end)` line. The `usb-bridge: session counters` line adds `ncm_in_urbs=ok/submitted`, `ncm_out_urbs=ok/submitted`, `ncm_out_discarded`, `ncm_pre_ready_drops`, `ncm_notifications`.

**Unexpected reboot (~22:02:48 UTC, about 2 min after the last capture) — assessment:**
- *Timeline.* `v8_after_probe.txt` was taken at 22:00:49 (uptime 306 s) with carplayd still retrying (`connecting`). `v8_post_stop.txt` was in fact captured **after** the reset, early in the next boot: its CoreDump listing shows slot `23` dated `Jan 1 2000` (clock not yet set) and `ip6tables -S` shows only the `lo` rules because BMW's firewall units had not loaded yet. It therefore says nothing about our cleanup; `v8_final_verify.txt` (after the deliberate DDP-restore reboot) shows the BMW rule set intact and no `ENTRYCARPLAY_*` chain. Netfilter state is not persistent, so a reset clears our chains anyway.
- *The core is a symptom, not the cause.* ResetManager creates one CoreDump slot per reset and writes the cores of processes that died during that reset (every earlier slot, including the deliberate install reboot in slot 22, holds `pclDbusLoop` cores; `pclDbusLoop` is a thread name, so the file is named after the thread that took the signal). `core.pclDbusLoop.241.gz` is 35 MB from a PID in the early-boot range, the same size class and PID range as Visit 5's `core.HmiMain3D.243.gz` (38 MB), which gdb showed was `SIGABRT`ed by another process (a lifecycle supervisor), not crashed. Large low-PID `pclDbusLoop` cores also exist from Visits 1, 2 and 6.
- *Our code paths at that time:* carplayd was in the wired retry loop (iPhone re-enumerating), the firewall jump rules were being added/removed with bounded `ip6tables` runs, and the hold flag created/removed. None of these run in a BMW process. The HMI plugin's reaper and firewall-cleanup run in detached threads and never block HmiMain3D's threads, and the plugin's stop path did not run (no `stop:` line in `app.log`).
- *Plausible link (not proven):* both unexpected resets (Visit 5 and Visit 8) happened while **DDPServer had been stopped by `ddp_handoff=1`** for several minutes (Visit 8: since 21:57:00, ~6 min) and while the iPhone kept re-enumerating, which makes BMW's iPod/MediaPlayer stack (`99-ipod.rules`, `vmostAuxInUSB`) react to every attach with DDPServer absent. A BMW lifecycle supervisor escalating a missing DDP node to a reset is consistent with the evidence but cannot be shown from the data we have.
- *Mitigation in this build:* carplayd writes `/var/local/data/CarPlay/last_run.txt` (UTC time, monotonic seconds, PID, connectivity state, DDP-stopped flag; rewritten atomically every 30 s and on every state change, `clean stop` on exit). After any unexpected reset this file pins carplayd's last state to within 30 s. No behaviour change for DDP handoff yet; Visit 9 keeps the session short after DDPServer is stopped (see step 6).

**Visit 9 Runbook (English):** package `carplay-visit.tar.gz` (visit-9 build; check `SHA256SUMS` and `BUILD_INFO.txt` first). Same flow as Visit 8, with these differences: `--keep-data` on every uninstall, the new `carplay.conf` keys, `usb-ncm` log capture, and the reboot breadcrumb.
1. **Pre-checks (read-only):** as Visit 8 step 1, plus:
   ```sh
   ssh root@169.254.1.0 '
     ls -la /var/local/data/CarPlay/identity.bin /var/local/data/CarPlay/lockdown_pairings.bin \
            /var/local/data/CarPlay/controllers.bin /var/local/data/CarPlay/last_run.txt 2>&1
     ls -la /var/local/data/ResetMgr/CoreDump/
   ' > v9_pre.txt
   ```
   Expected: the three data files from Visit 8 exist (only `ls`, never print their contents).
2. **Uninstall the Visit 8 build, keeping identity and pairing data (dry-run first):**
   ```sh
   ssh root@169.254.1.0 '
     sh /var/local/data/CarPlay/.install-backup/uninstall.sh --keep-data --dry-run &&
     sh /var/local/data/CarPlay/.install-backup/uninstall.sh --keep-data
   '
   ```
3. **Install the Visit 9 build (dry-run first), then reboot:** identical to Visit 8 step 3.
4. **Configure** as Visit 8 step 4 and add two lines to `carplay.conf`:
   ```
   wired_ncm_class_requests=1
   wired_ncm_device_mac=1
   ```
   `carplayd --compat --wired` must show `ncm_class_requests=1 ncm_device_mac=1` in the `config` line, plus `@ok|firewall` and `@ok|udev_usbcfg`.
5. **Captures:** as Visit 8 step 5 (revert probe, optional tcpdump on `carplay0`).
6. **Plug iPhone + Start CarPlay.** Do **not** tap *Forget This Car* on the iPhone. Watch `tail -f /tmp/entry-carplay-service.log`. Expected order: `usb-ncm: CDC-NCM function: control iface 3 ... data iface 4 ...`, `iMACAddress string #18 = "..." -> host MAC ...`, `SET_INTERFACE(data iface 4, alt 0) rc=ok`, `GET_NTB_PARAMETERS rc=ok ...`, `SET_INTERFACE(data iface 4, alt 1) rc=ok`, `SET_ETHERNET_PACKET_FILTER(0x001e) rc=ok`, `tap: TAP carplay0 up (... mac=<the iMACAddress>)`, possibly `NCM notification #1: NETWORK_CONNECTION ...`, then the USBMUX/Lockdown/iAP2 lines and `wired 0x4301 CarPlayStartSession sent`. Then one of:
   - (A) `usb-ncm: CDC-NCM data path open (...)` and `conn: wired NCM data path opened N ms after 0x4301` (maybe followed by `repeated 0x4301`): the fix worked; expect AirPlay `/info` / pair-verify on TCP 7000. Let the session run.
   - (B) Only `usb-ncm: NCM link closed (iPhone NAKs the data path) (periodic, ...)` lines until `wired handoff timeout`: let **one** more retry run, then set `wired_ncm_class_requests=0` in `carplay.conf`, Stop + Start CarPlay (no reboot needed) and try once more (DiPlay mode: no NCM class requests at all). Record which mode, if any, opened the link.
   - Keep the time between the first Start (DDPServer stop) and step 9 under ~5 minutes unless (A) happened.
7. **Mid-session snapshot:** as Visit 8 step 7, plus `ip -6 neigh show dev carplay0`; save as `v9_mid.txt`.
8. **Pull logs:**
   ```sh
   ssh root@169.254.1.0 'grep -E "usb-ncm|usb-bridge|conn:|wired-mux: (USBMUX v2 ready|carkit)" /tmp/entry-carplay-service.log' > v9_ncm.txt
   scp root@169.254.1.0:/tmp/entry-carplay-service.log root@169.254.1.0:/var/local/data/CarPlay/app.log \
       root@169.254.1.0:/var/local/data/CarPlay/last_run.txt root@169.254.1.0:/tmp/v9_revert.tar.gz .
   ```
9. **Stop and verify rules are gone:** as Visit 8 step 9 (`v9_post_stop.txt`), **plus `uptime` and `ls -la /var/local/data/ResetMgr/CoreDump/` at the top**, so a reset before this step is obvious.
10. **Revert and reboot:** as Visit 8 step 10, but with `uninstall.sh --keep-data` (both the dry run and the real run) so Visit 10 keeps the same identity.
11. **If the head unit resets unexpectedly at any point:** as soon as SSH works again, before anything else:
    ```sh
    ssh root@169.254.1.0 'date; uptime; cat /var/local/data/CarPlay/last_run.txt; ls -la /var/local/data/ResetMgr/CoreDump/' > v9_after_reset.txt
    ```
    Note the wall-clock time of the reset as precisely as possible; `last_run.txt` shows carplayd's state at most 30 s before it.

### 18. Visit 9 Result & Visit 9b Hot-Swap — AirPlay session closes ~280 ms after video starts

**Visit 9 (2026-11-23):** the CDC-NCM fix worked. The data path opened 498 ms after the NCM setup, `0x4301` went out, the iPhone connected over AirPlay (`iPhone14,5`), the session reached `active_session`, video started and the SPS/PPS (32 B) were cached. About 280 ms later `video: stopped (received=0 ...)` and `conn: tearing down wired session: AirPlay session ended`, followed by a retry every 4-7 s that never ended (each session reached active, which reset the retry backoff). `netstat` showed our `:7000` side in `FIN_WAIT1`, so carplayd closed the connections. The reason was invisible: `Session::close()` reasons only went to `SessionListener::onDebugLog()`, whose default does nothing and which the daemon did not override.

**Changes in the 9b build (carplayd only; `libEntryCarPlay.so` unchanged):**
- The daemon overrides `onDebugLog()`: every RTSP request is logged at INFO as `airplay: airplay rtsp <METHOD> <path> CSeq <n> -> <status> (<in>B in, <out>B out, plaintext|encrypted)`, and every close reason (parser error, control decrypt failure, pre-verify budget, handler failure, event channel failure) at WARN.
- `SessionServer::closeActiveSession()` logs who closed the session: `airplay: closing AirPlay session: control: peer EOF (iPhone closed TCP)`, `... control: session closed itself (see airplay log)`, `... media stream ended (see media log)`, `... session_server.cpp:<line>`, and `airplay: event channel peer EOF|read error`.
- The screen stream logs why it ended (`media: screen type 110 ended (<reason>) after N config(s), N frame(s), N other message(s)`: peer EOF, read error, header parse, payload cap, frame decrypt failure), the first decrypted frame, and skipped message types.
- **Bug fix:** the screen packet type is byte 4 of the 128-byte header only (DiPlay `ScreenStream.kt`), not a little-endian 16-bit value at offset 4. A video frame with a non-zero byte 5 was treated as an unknown message and dropped, which would explain `received=0`. *Not proven until the 9b log shows it.*
- New `carplay.conf` key `log_level=debug|info|warn` (default `info`).
- Retry cap: after 5 wired AirPlay sessions in a row that each ended within 10 s, connectivity gives up (`state usb_error`, firewall hole closed, no more retries), so DDPServer is not kept stopped by an endless loop. Stop + Start CarPlay resets it.

**Hot-swap check:** after replacing `/opt/carplay/carplayd`, `grep -E "airplay:|media: screen|closing AirPlay session|short in a row" /tmp/entry-carplay-service.log` must show the RTSP lines and the close reason of the next session.

### 19. Visit 9b Result & Visit 10 Runbook — audio routing, DDPServer downtime logging

**Visit 9b (alpha.7, `d556383`):** CarPlay video works over wired USB. The home screen rendered, a 45 s session ended with `video: stopped (received=1034 dropped=0 idr=1)`, and iDrive knob navigation worked (`older CCS (E5.01, C10/C20)`). The byte-4 screen opcode fix was the cause of the earlier teardown. Two blockers remain:
1. **No audio:** `ALSA pcm_dshare.c:787:(snd_pcm_dshare_open) destination channel specified in bindings is already used` and then `evo_audio: cannot open ALSA playback entertainment (44100 Hz, 2 ch)`. `pcm.entertainment` is a plug over `pcm.01ch` (dshare, `ipc_key 1024`, bindings 0/1 of the 8-channel Dirana slave), shared with `mmi`, `dmb` and `ipc`. `vmostAuxInBT` (BMW's Bluetooth audio source) holds bindings 0/1. Other slots: `navi`/`a4a_int` → 2, `tel_out1/2` → 3, `voicenote`/`voiceprompt` → 4, `tts` → 5, `carplay_alt` → 6 (mono), and `7ch` (binding 7) has no named user.
2. **Unit resets ~5.5–6.5 min after `ddp_handoff` stops DDPServer** (three data points: Visit 5 ~5.7 min, Visit 9 ~5.5 min, Visit 9b ~6.4 min with a healthy session; runs stopped within ~3 min never reset; no core dump). Not proven; see below.

**How Android Auto audio works on this unit:** the Android Auto reference does not play media audio itself. It removes the AA media channel from the service discovery response ("media over Bluetooth") and turns the guidance channel into system audio, so the phone keeps media, prompts and calls on its Bluetooth link and BMW's own Bluetooth source (`vmostAuxInBT`, the holder of `entertainment` 0/1) plays them. CarPlay has the same switch: DiPlay's "car Bluetooth audio" option (`disableAudioOutput`) offers no CarPlay audio in `/info` (the audio feature bits are cleared and `audioFormats`/`audioLatencies` are left out), so the iPhone keeps audio on Bluetooth. No HMI or vmost source-switch API is needed for this path, and no BMW audio process is touched. We found no clear, safe API in the AA reference or our plugin for asking BMW to switch the entertainment source away from Bluetooth.

**Constraint:** Visit 3 showed that stopping DDPServer (`ddp_handoff=1`) ends BMW Bluetooth audio until a reboot. So `audio_output=bluetooth` needs `ddp_handoff=0`. MFi authentication then shares `/dev/i2c-0` with a running DDPServer. Linux `i2c-dev` allows that (each transfer holds the adapter lock), and DDPServer only uses the chip for its own iPod-mode iAP session, which does not exist while the iPhone is in configuration 6. A multi-step signature could still collide with a DDPServer transfer; carplayd logs MFi errors if that happens.

**Changes in this build:**
- `audio_output=carplay|bluetooth` (default `carplay`). `bluetooth` sets `AirPlayConfig::disable_audio_output`, which drops the CarPlay audio offer from `/info` as above and logs `audio: audio route: audio_output=bluetooth ...` at start (with a warning if `ddp_handoff=1`).
- `audio_main_pcm` / `audio_alt_pcm`: comma lists of ALSA PCM names tried in order (default main `entertainment,7ch`, alt `carplay_alt`). Each candidate is opened with the stream's channel count and, for 2 channels, again with 1 channel; every attempt is logged (`evo_audio: audio route: open ALSA <pcm> ... failed: ...`, `audio route: main stream -> fallback ALSA 7ch ...`). `a4a_int` (binding 2, shared with BMW `navi`) is deliberately not in the default list because it would block BMW navigation prompts while CarPlay plays; whether the Dirana DSP routes `7ch` to the speakers is unknown and must be tested.
- DDPServer: every stop is logged as `ddp: DDPServer stopped: window N starts at t=<monotonic ms> ...`, and `last_run.txt` now carries `ddp_stopped` (currently stopped), `ddp_windows`, `ddp_stopped_total_s` and `ddp_ever_stopped`. An optional lend-back policy (`ddp_lend_back=1`, default **0**, `ddp_max_stopped_sec=30..300`, default 180) restarts DDPServer with `systemctl start` (bounded, SIGTERM-only cleanup) once the AirPlay session is active or no wired session is in progress, stops it again before the next wired session only if the restarted DDPServer holds `/dev/i2c-0`, and enforces the ceiling (ends the wired session and restarts DDPServer). It is off until the reset theory is confirmed; it does not restore BMW Bluetooth audio (Visit 3).

**Visit 10 Runbook (English):**
1. **Install:** either hot-swap only `carplayd` (stop CarPlay from the menu, `cp carplayd /opt/carplay/carplayd` with `/` remounted rw and back to ro, check `sha256sum`), or reinstall the full package with `uninstall.sh --keep-data` followed by `install.sh` and `systemctl reboot` (Visit 9 runbook steps 2–3). `libEntryCarPlay.so` is unchanged from alpha.6.
2. **Test A — Bluetooth audio (primary):** pair the iPhone with the car over Bluetooth first (BMW phone menu) and check that music plays over BMW Bluetooth audio without CarPlay. Then set in `carplay.conf`:
   ```
   audio_output=bluetooth
   ddp_handoff=0
   mfi_i2c=/dev/i2c-0:0x10
   ```
   Reboot once (DDPServer must be running; `pidof DDPServer`), start CarPlay, play music in CarPlay, make a test call, trigger a Siri prompt. Expected: `audio route: audio_output=bluetooth` in the log, no `evo_audio` open attempts, audio from the BMW Bluetooth source. Watch for `mfi` errors during authentication (shared bus). No `ddp: DDPServer stopped` line should appear, and the unit should not reset (keep the session > 8 min).
3. **Test B — ALSA fallback (backup):** `audio_output=carplay`, `ddp_handoff=1` (or `0` if Test A showed the shared bus works), default `audio_main_pcm`. Expected log: `open ALSA entertainment ... failed`, then `main stream -> fallback ALSA 7ch`. Report whether anything is audible. Optionally `audio_main_pcm=entertainment,a4a_int` (this blocks BMW nav prompts while it plays).
4. **DDPServer downtime monitoring** (any test with `ddp_handoff=1`): note the `ddp: DDPServer stopped: window ...` time, then every minute `ssh root@169.254.1.0 'cat /var/local/data/CarPlay/last_run.txt; uptime'`. Stop CarPlay before 5 minutes unless you are testing the reset. After any reset, capture `last_run.txt` and the CoreDump listing first (Visit 9 runbook step 11).
5. **Pull logs:** `grep -E "audio|evo_audio|ddp|mfi|airplay:|media: screen" /tmp/entry-carplay-service.log`, plus `last_run.txt`, `app.log` and the full service log.

*Minor:* `media: screen type 110: skipped message opcode 2 (0 bytes)` about once per second is an empty keep-alive message on the screen stream and is harmless (the log is limited to the first three). The empty CarPlay home-screen tile next to Calendar was not investigated.

### 20. Visit 10 Results & Visit 11 Runbook — OEM vMOST audio routes, wireless readiness

**Visit 10 (alpha.8, `fbdde22`, 2017 F20 `HU_ENTRYNAV2`, `/etc/version` `202402191339`):**
1. **Wired video and iDrive knob work** (133–1034 H.264 frames per session, 0 dropped; `older CCS (E5.01, C10/C20)`).
2. **Test A / A2 (`audio_output=bluetooth`, `ddp_handoff=0`):** the MFi probe on the shared `/dev/i2c-0` **succeeded while DDPServer was running** (`dev=0x05 fw=0x01 proto=2.0 id=0x00000200`), and the unit ran **16+ minutes with 0 unexpected resets**. But the wired USB switch 2→6 failed while DDPServer was alive: with `detach_usbfs_driver=0` usbfs blocked the claim; with `detach_usbfs_driver=1` `SET_CONFIGURATION(6)` returned 0 and BMW's `DDPServer`/`vmostAuxInUSB` reset the iPhone to `bConfigurationValue=0` within 200–250 ms (8/8 retries). **Wired CarPlay therefore still needs DDPServer stopped; wireless does not.**
3. **Test B (`audio_output=carplay`, `audio_main_pcm=entertainment,7ch`, `ddp_handoff=1`):** `entertainment` (`01ch`) failed with `destination channel specified in bindings is already used` (`auxbt` = `vmostAuxInBT` keeps `/dev/snd/pcmC0D0p` open even after DDPServer stops). Bare `7ch` failed with `Sample format not available for PLAYBACK` (`pcm.7ch` is a bare `dshare`, `S32_LE`, 8 ch, no `plug`). ResetMgr reset at `ddp_stopped_total_s=343` (~5 m 43 s, CoreDump 26): **stopping DDPServer causes the ~5.5–6.5 min reset.**
4. **Test B2 (`audio_main_pcm=entertainment,plug:7ch,carplay_alt`, `ddp_handoff=1`, iDrive switched to FM radio):** with FM selected `auxbt` released `01ch` and `evo_audio: opened ALSA playback entertainment (44100 Hz, 2 ch)`, but **nothing was audible** (only FM): opening the PCM does not connect the TDM slot to the Dirana amplifier.
5. **Explanation (AA-EntryNav, `platform/audio_route.*`):** BMW's audio manager connects a PCM to the speakers only when asked over vMOST `ConnectionMaster` (`FBlock 0x03`, `inst 0x00`): `0x053 BuildHighSyncConnection` / `0x054 RemoveHighSyncConnection`, `StartResultAck` (OpType 6), payload `[handle u16 BE][route u16 BE]`; the car answers `ProcessingAck` (0xA) about once per second, then `ResultAck` (0xD) or an error (0x9 / 0xF). Route `0x315` = CarPlay main media → `pcm.entertainment` (BT audio unselected so `auxbt` releases `01ch`, Dirana speakers, volume knob); `0x31A` = CarPlay alt audio → `pcm.carplay_alt` (radio ducked).

**Changes in alpha.9:**
- **vMOST audio routes** (`audio_route.{hpp,cpp}`, `vmost_audio_route=1` default, `--no-vmost-audio-route`). With `audio_output=carplay` the main stream asks for `0x315` before its first `entertainment` open and the alt stream for `0x31A` before `carplay_alt`. While the route is being built, only the primary PCM is retried (250 ms → 1 s backoff, up to 6 s); then the fallback chain runs once (immediately if the car refuses the route). `0x315` is kept for the AirPlay session; `0x31A` is given back 2 s after the last prompt. Every route asked for is removed (`0x054`) after the ALSA handles close on session end, `STOP`, daemon exit and SIGTERM/SIGINT exit, even if the build timed out.
- Each request runs in a bounded child `carplayd --audio-route build|remove <hex>` (no shell; 12 s/6 s wait + 3 s margin; handle `0xA5nn`; one libvmostclient connection per process, carplayd's own is EvoKnob's). Log lines (`grep audio_route`): `BuildHighSyncConnection requested`, the child's `... StartResultAck handle 0xa5nn payload a5nn0315`, `ResultAck after N ms (K ProcessingAck) -> connected to the speakers` or `refused by the car (OpType 0x9)` / `no final answer`, and `vMOST route 0x315 build: granted in N ms`. `evo_audio` logs `opened ALSA playback entertainment ... under vMOST route 0x315 (held, N retries)`. At exit: `vMOST routes shut down (drained; ... builds=1 removes=1 granted=2 ...)`.
- Default main chain is now `entertainment,plug:7ch`.
- **Wireless fixes** (see `docs/CONNECTIVITY.md` "Wireless readiness audit"): Wi-Fi AP switch via `carplayd --wlan-ap on|off` child (the in-process vMOST session would have broken EvoKnob), scoped wireless firewall hole `ENTRYCARPLAY_WIN/WOUT` on the AP interface (IPv6 + IPv4), `libvmostclient` absolute-path fallback, hostapd fallback on 2.4 GHz channel 6, DDPServer logging for wireless.
- `libEntryCarPlay.so` is unchanged (none of its objects changed), so Visit 11 can hot-swap `carplayd` alone.

**Visit 11 Runbook (English).** Package: `carplay-visit.tar.gz` (alpha.9). Check `sha256sum -c carplay-visit.tar.gz.sha256`, then inside `carplay-visit/`: `sha256sum -c SHA256SUMS` and `BUILD_INFO.txt`.

1. **Install (hot-swap carplayd only):** stop CarPlay from the menu, then
   ```sh
   scp carplay-visit/carplayd root@169.254.1.0:/tmp/carplayd.alpha9
   ssh root@169.254.1.0 '
     sha256sum /tmp/carplayd.alpha9; mount -o remount,rw /
     cp /opt/carplay/carplayd /opt/carplay/carplayd.alpha8 && cp /tmp/carplayd.alpha9 /opt/carplay/carplayd
     chmod 0755 /opt/carplay/carplayd; sync; mount -o remount,ro /
     /opt/carplay/carplayd --version; /opt/carplay/carplayd --compat | grep -E "config|firewall|mfi"'
   ```
   `--compat` must show `vmost_audio_route=1` (and the wireless keys). Before any test, note `ls /var/local/data/ResetMgr/CoreDump/` and `pidof DDPServer vmostAuxInBT`.
2. **Route helper dry run (no iPhone, ~1 min, optional but recommended):** with BMW radio playing, run
   `ssh root@169.254.1.0 'LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib /opt/carplay/carplayd --audio-route build 315; echo rc=$?'`
   Expect `ResultAck after ... -> connected to the speakers`, `rc=0`, and iDrive leaving its Bluetooth/radio source. Then `... --audio-route remove 315` (`rc=0`): the radio must come back. `rc=3` = the car refused, `rc=4` = no answer, `rc=5` = vMOST not reachable — send the output back and skip Test 1.
3. **Test 1 — wired CarPlay + vMOST audio (~2 min):** `carplay.conf`:
   ```
   wired=1
   wireless=0
   mfi_i2c=/dev/i2c-0:0x10
   ddp_handoff=1
   audio_output=carplay
   vmost_audio_route=1
   audio_main_pcm=entertainment,plug:7ch
   audio_alt_pcm=carplay_alt
   ```
   Reboot (or restart the service), plug the iPhone, start CarPlay, play music for ~30 s: **speakers must play CarPlay audio** and the **iDrive volume knob must change its level**. Trigger one Maps prompt or Siri (alt `0x31A`: radio ducked/prompt audible). Then end CarPlay from the menu **within ~2 min of the DDPServer stop** (the ~5.5 min reset still applies to `ddp_handoff=1`). Expected: `audio_route: vMOST route 0x315 remove: granted` and BMW radio/BT audio returns **without a reboot**. Grep: `grep -E "audio_route|evo_audio|audio route|ddp:" /tmp/entry-carplay-service.log`.
4. **Test 2 — wireless CarPlay with DDPServer running (primary goal, ~10 min):** `carplay.conf`:
   ```
   wired=0
   wireless=1
   mfi_i2c=/dev/i2c-0:0x10
   ddp_handoff=0
   audio_output=carplay
   vmost_audio_route=1
   wireless_firewall=1
   wireless_firewall_ipv4=1
   ```
   (Fallback variant: `audio_output=bluetooth` with the iPhone paired to the car.) Pair/connect the iPhone over Bluetooth, start wireless CarPlay. Expected log order: ALPS slot 5 borrow, iAP2 identification + MFi auth (shared bus, DDPServer alive), `evo-wlan: helper --wlan-ap on 2000: exit=0 ... switched_on_by_us=...`, `car-native Wi-Fi AP ready on wlan0`, `wireless firewall: opening ACCEPT hole on wlan0`, `firewall: ... rc=0`, `0x5703` / `0x4301` sent, then AirPlay `/info` + pair-verify over Wi-Fi and the iDrive knob still working (EvoKnob unaffected by the AP switch). While it runs: `ssh ... 'ip6tables -S | grep ENTRYCARPLAY; iptables -S | grep ENTRYCARPLAY; iw dev; pidof DDPServer'`. Keep the session > 8 min: **0 resets expected** (`ddp: DDPServer stopped` must never appear). Verify audio (route `0x315`), then end CarPlay, start **Android Auto** (AA-EntryNav) and back to CarPlay **without a reboot**; after CarPlay stops, `ip6tables -S | grep -c ENTRYCARPLAY` must print `0`.
5. **Pull logs and state:** service log, `app.log`, `last_run.txt`, CoreDump listing (compare with step 1), `ip6tables -S`, `iptables -S`, `cat /proc/asound/card0/pcm0p/sub0/status` while music plays.
6. **Rollback:** `cp /opt/carplay/carplayd.alpha8 /opt/carplay/carplayd` (rw remount), or `vmost_audio_route=0` / `wireless_firewall=0` in `carplay.conf`.

### 21. Visit 11 Results & Visit 12 Runbook — USB ownership isolation (Path A), vMOST ErrorAck payloads

**Visit 11 (alpha.9, `1c543d2`, same 2017 F20 `HU_ENTRYNAV2`, `/etc/version` `202402191339`):**
1. **No Wi-Fi antenna is fitted on this car, so wired USB CarPlay is the only target.** Test 2 (wireless) was skipped.
2. **Route helper dry run (DDPServer running, FM playing):** `carplayd --audio-route build 315` sent `0x03.00.053` StartResultAck (handle `0xa528`, payload `a5280315`) and got **no answer at all in 12 s** (0 ProcessingAck, `rc=4`). The remove got no answer either.
3. **Test 1 (`ddp_handoff=1`, `audio_output=carplay`, `vmost_audio_route=1`):** wired CarPlay reached `active_session` twice (186 and 511 H.264 frames, 0 dropped). `0x315` build was answered with **OpType `0x9` (ErrorAck) after 17–27 ms** on every attempt (0 ProcessingAck), and so was the `0x054` remove. alpha.9 did not log the ErrorAck payload. One session also hit a transient `pcm_dshare.c:699: unable to create IPC shm instance` (stale dshare shm segment, `shm_nattch=0`). ResetMgr rebooted the unit at `ddp_stopped_total_s=324`.
4. **The "reverted to 0" lines are the iPhone leaving the bus.** In alpha.9, `sysfs bConfigurationValue=0 … interfaces=[]` meant the sysfs node could not be read. In Visit 11 Test B (DDPServer stopped) each such line lines up with a dmesg `USB disconnect` (dmesg runs ~0.75 s ahead of the log clock), and the phone came back with a new devnum in default mode. It was not a configuration revert. In the same test, after `URB status=-71` the phone also showed `device not accepting address … error -71`, so the link was electrically marginal for a while.
5. **Why Visit 10 Test A/A2 failed with DDPServer alive (static analysis, `CAR_VISIT.md` §20 and the alpha.10 investigation):**
   - DDPServer (`auxmms`, `CapabilityBoundingSet=` empty) opens `/dev/bus/usb/BBB/DDD` itself (BMW `99-ipod.rules` gives it `0666`). It does this when `vmostAuxInUSB` asks over `ddp://127.0.0.1:30001?PATH=iap://usb:///dev/bus/usb/…`, and it claims interface 2 (HID iAP) of **every** new device, including the 6-configuration device after our mode switch.
   - With `detach_usbfs_driver=1` the phone dropped off 175–250 ms after `SET_CONFIGURATION(6)` on 8/8 attempts. With DDPServer stopped it did so on ~3 of 10.
   - BMW userspace issues `USBDEVFS_RESET` on attach (Visit 2 dmesg `reset high-speed USB device number 2`, again 40 s later; Visit 11 `816.647`, before carplayd ran).
   - Whether DDPServer resets the phone or sends an ep0 request after losing its claim is not known yet. Test A2 had no dmesg. Path A makes the question moot.
6. **vMOST:**
   - The ErrorAck payload is `[SenderHandle u16][ErrorCode u8][ErrorInfo…]`. Evidence: CARPLAY's `CVMostCARPLAY::onBuildHighSyncConnectionErrorAckCallback(unsigned short, unsigned char, CSvcStream)` and libvmostcpp's `SenderHandle=0x%.4x, ErrorCode=0x%.2x, ErrorInfo=%s`.
   - AA-EntryNav's successful `0x315` was on G20 head units (`202111011321`, `202306092158`) with CarPlay coded in. On this F20, BMW's own CarPlay never activated (FSC coding fails), so the audio manager probably has no CarPlay source. That is a hypothesis; the ErrorCode will tell.
   - The IMC plugin (`libvmostpluginimc.so` `ImcConnection::Send`) silently drops FBlock `0x24` functions `0xC78/0xC79/0xCA3/0xCA4/0xCA7` ("Black list"). For FBlocks that are neither registered locally nor remotely it also drops messages addressed to its own node. Either can explain "no answer at all".

**Changes in alpha.10:**
- **Path A — USB ownership isolation (`usb_own_isolate=1` default, `usb_own_return=reset|chmod|none`, default `reset`; `include/carplay/platform/usb_own_isolate.hpp`).**
  - carplayd creates `/run/entry-carplayd-usbown` **before** the Apple `0xC0/0x52` mode switch, and again before `SET_CONFIGURATION` if the phone arrived already in CarPlay mode.
  - The updated `99-ipod_entrycarplay-usbcfg.rules` adds one line: while the flag exists, every new Apple `usb_device` node gets `OWNER:="root", GROUP:="root", MODE:="0600"` (final in udev 206). DDPServer can no longer open the CarPlay-mode phone, so **no usbfs detach is needed and DDPServer, BMW Bluetooth audio and the ResetMgr supervisor stay alive** (`ddp_handoff=0`).
  - The flag survives the mode-switch re-enumeration, iPhone drop-outs and the wired retries (it belongs to the connectivity layer, not the per-attempt bridge).
  - It is removed on CarPlay stop (STOP / SIGTERM / SIGINT / daemon exit), on wired give-up, and by the startup stale-flag cleanup. `uninstall.sh` and the systemd unit's `ExecStopPost` remove it too.
  - Giving the phone back (`usb_own_return=reset`): carplayd restores the node permissions it recorded from the phone's pre-switch BMW node (normally `0666 0:1004`), then issues **one** `USBDEVFS_RESET`. If the phone re-enumerates in default mode, DDPServer sees a fresh device. If it stays in CarPlay mode, BMW's iPod/USB source returns at the next replug. `chmod` skips the reset; `none` leaves the node alone (replug needed).
  - `libEntryCarPlay.so` is byte-identical to alpha.6–9, so the HMI plugin's crash cleanup does not know the new flag. After a carplayd **crash**, Apple USB nodes created before the next carplayd start stay `0600`, until that start's stale cleanup or a reboot (`/run` is tmpfs).
- Log lines (`grep -E "usbown|usb:" /tmp/entry-carplay-service.log`):
  - `usbown: created hold flag /run/entry-carplayd-usbown (before CarPlay mode switch: … (BMW node was 0666 0:1004))`
  - `usbown: /dev/bus/usb/003/NNN (6 configs): node 0600 0:0 -> isolated from BMW MediaPlayer (DDPServer cannot open it)`, or a `NOT isolated` warning if the rule is missing or not reloaded
  - `usbown: removed hold flag … (carplayd stopping)`, `restored BMW permissions 0666 0:1004`, `USBDEVFS_RESET issued (one, bounded)`
- `usb:` now says `the iPhone left the bus N ms after SET_CONFIGURATION(6) (sysfs node gone: …)` instead of the misleading "reverted to 0".
- **vMOST:**
  - `audio_route` logs the raw final answer: `route 0x315: ErrorAck payload a5a0410315 (SenderHandle 0xa5a0; ErrorCode 0x41 not available; ErrorInfo 0315)`, with MOST error names.
  - "No answer" lines now count unrelated vMOST messages.
  - `kMostOpErrorAck` = 0x9 and `kMostOpError` = 0xF (the names were swapped; the values and wire behaviour are unchanged).
- **MFi on a shared `/dev/i2c-0`:** NACK/busy retries (EREMOTEIO 121) are counted outside the expected "signature in progress" polling and logged once per operation. Example: `mfi-i2c: transient NACK at register 0x21 (errno 121 …); retrying every 20 ms for up to 2000 ms`, then `challenge signing succeeded after N NACK/busy retries …`. The existing non-blocking 20 ms × 2 s retry budget is unchanged.
- **`audio_output=bluetooth` on wired:** the wired iAP2 identification declares only the USB host transport and no `BluetoothTransportComponent` (now covered by a test). So iOS has no iAP2 reason to tie BMW's A2DP link to the CarPlay accessory. Whether iOS keeps A2DP during an active wired CarPlay session is a Visit 12 measurement.
- `usb_revert_probe.sh` samples now carry `own=0|1 node=<mode:uid:gid>`, and `static.txt` reports the ownership flag.
- `carplayd --compat`:
  - `usb_own`: `@ok` when the installed rule file has the `entry-carplayd-usbown` line with `MODE:="0600"`. `@warn` for a pre-alpha.10 rule, a missing or unreadable rule, or `usb_own_isolate=0` with `ddp_handoff=0`.
  - `usb_own_flag`: `@info` while the flag exists.
  - The `config` line shows `usb_own_isolate` and `usb_own_return`.

**Visit 12 Runbook (English).** Package: the `EntryNav2-CarPlay-visit12/` folder (`carplay-visit.tar.gz`, standalone `carplayd` and `99-ipod_entrycarplay-usbcfg.rules`, each with a `.sha256`).
- On the laptop:
  - `sha256sum -c carplay-visit.tar.gz.sha256 carplayd.sha256 99-ipod_entrycarplay-usbcfg.rules.sha256`
  - inside `carplay-visit/`: `sha256sum -c SHA256SUMS`, then read `BUILD_INFO.txt`
- No reboot is needed to install.

0. **Before anything:** `ssh root@169.254.1.0 'cat /etc/version; uptime; ls /var/local/data/ResetMgr/CoreDump/; pidof DDPServer vmostAuxInBT vmostAuxInUSB; ls -ln /dev/bus/usb/003/'`. Unplug the iPhone.
1. **Hot-swap carplayd + the udev rule:**
   ```sh
   scp carplayd 99-ipod_entrycarplay-usbcfg.rules root@169.254.1.0:/tmp/
   ssh root@169.254.1.0 'mkdir -p /tmp/carplay-stage' && scp -r carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage/
   ssh root@169.254.1.0 '
     sha256sum /tmp/carplayd /tmp/99-ipod_entrycarplay-usbcfg.rules
     mount -o remount,rw /
     cp -p /opt/carplay/carplayd /var/local/data/CarPlay/carplayd.alpha9
     cp -p /etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules /var/local/data/CarPlay/99-ipod_entrycarplay-usbcfg.rules.alpha9
     cp /tmp/carplayd /opt/carplay/carplayd && chmod 0755 /opt/carplay/carplayd
     cp /tmp/99-ipod_entrycarplay-usbcfg.rules /etc/udev/rules.d/ && chmod 0644 /etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules
     sync; mount -o remount,ro /; grep " / " /proc/mounts
     udevadm control --reload-rules
     md5sum /etc/udev/rules.d/99-ipod.rules   # must still be 9465de79d8979572904b2c48f126f847
     LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib /opt/carplay/carplayd --compat --wired | grep -E "config|udev_usbcfg|usb_own|mfi"'
   ```
   `--compat` must show `@ok|usb_own|… has the ownership rule …` and `usb_own_isolate=1 usb_own_return=reset`.
2. **Rule dry check (iPhone unplugged → plugged, CarPlay NOT started):**
   - `ssh root@169.254.1.0 'touch /run/entry-carplayd-usbown'`, plug the iPhone, wait 5 s, then `ls -ln /dev/bus/usb/003/`. The iPhone node must be `crw------- 0 0`.
   - Then `rm /run/entry-carplayd-usbown`, unplug, replug: the node must be back to `crw-rw-rw- 0 1004` (BMW). Unplug.
   - Also record `udevadm test --action=add /sys/bus/usb/devices/3-1 2>&1 | grep -E "99-ipod|MODE|OWNER|GROUP|RUN"` once with the flag present.
3. **Test 1 — Path A, wired CarPlay with DDPServer alive (main test, ≥ 20 min):**
   - `carplay.conf`:
     ```
     enabled=1
     wired=1
     wireless=0
     mfi_i2c=/dev/i2c-0:0x10
     ddp_handoff=0
     detach_usbfs_driver=0
     usb_cfg_hold=1
     usb_own_isolate=1
     usb_own_return=reset
     usb_sysfs_config_fallback=0
     wired_firewall=1
     wired_ncm_class_requests=1
     wired_ncm_device_mac=1
     audio_output=bluetooth
     log_level=info
     ```
   - Pair/connect the iPhone to the car over Bluetooth (BMW BT audio), then start these captures in separate SSH sessions:
     - `dmesg -w > /tmp/v12_dmesg.txt`
     - `udevadm monitor --kernel --udev --property --subsystem-match=usb > /tmp/v12_udev.txt`
     - `sh /tmp/carplay-stage/probe/usb_revert_probe.sh --duration 300 --out-dir /tmp/v12_revert`
     - A 30 s loop: `while :; do date; uptime; pidof DDPServer vmostAuxInBT vmostAuxInUSB; ls -ln /dev/bus/usb/003/; ls /var/local/data/ResetMgr/CoreDump/ | tail -2; sleep 30; done > /tmp/v12_watch.txt`
   - Plug the iPhone and start CarPlay from iDrive.
   - Expected:
     - `usbown: created hold flag … before CarPlay mode switch`
     - `usbown: … (6 configs): node 0600 0:0 -> isolated`
     - `switched Apple USB configuration 2 -> 6 … stable for 750 ms` with **no** `held by 'usbfs'` and **no** `left the bus`
     - USBMUX/Lockdown, MFi auth (watch `mfi-i2c` retry lines), AirPlay video, knob
   - Play music for ≥ 5 min: **it must come out of the car speakers over BMW Bluetooth audio** (iDrive Bluetooth source). Note whether iOS moves audio to "CarPlay" instead (no sound) or keeps A2DP.
   - Keep the session running ≥ 20 min. The **DDPServer pid must not change**, `ddp: DDPServer stopped` must never appear, and **no new CoreDump slot / no reboot** may occur.
   - Stop CarPlay from iDrive. Expected: `usbown: removed hold flag … (carplayd stopping)`, `restored BMW permissions 0666 0:1004`, `USBDEVFS_RESET issued`, then either a re-enumeration with BMW's node `0666 0:1004` (BMW USB/iPod source back) or note that a replug was needed.
   - Then switch to **Android Auto and back to CarPlay without a reboot**.
   - If the phone still drops off (`left the bus`), keep the `dmesg -w` capture: a `reset high-speed USB device` line just before the disconnect means a userspace reset; a plain `USB disconnect` means the phone left by itself.
4. **Test 2 — vMOST ErrorAck probe (no iPhone needed, ~2 min, DDPServer alive):**
   - Run each of these (all via `LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib /opt/carplay/carplayd --audio-route …; echo rc=$?`):
     - `build 315`
     - `remove 315`
     - `build 31a`
     - `remove 31a`
   - Run the set three times: (a) BMW radio playing, (b) BMW Bluetooth audio playing, (c) media source off.
   - Send back every `ErrorAck payload …` / `Error payload …` line (ErrorCode + ErrorInfo) and every `no final answer … unrelated vMOST messages` line.
   - `rc=0` (granted) means the speakers switch. Run `remove` right after.
5. **Optional Test 3 — diagnostics only, skip if Test 1 worked:** the Visit 10 A2 replay (`usb_own_isolate=0`, `ddp_handoff=0`, `detach_usbfs_driver=1`), with the step-3 `dmesg -w` capture, for **one** attempt. Stop CarPlay right after the first `left the bus`.
6. **Read-only binary collection into the private Assets folder (never into the repository):**
   ```sh
   mkdir -p ~/EntryNav2-CarPlay-Assets/hu-binaries-202402191339
   cd ~/EntryNav2-CarPlay-Assets/hu-binaries-202402191339
   ssh root@169.254.1.0 'tar -czf - /opt/app/usr/MediaPlayer/bin /opt/app/usr/MediaPlayer/lib \
       /usr/local/bin/ResetManager /usr/local/bin/vmostd /usr/local/bin/ipcvmost \
       /etc/systemd/system /etc/udev/rules.d /etc/vmostd 2>/dev/null' > hu-binaries.tar.gz
   ssh root@169.254.1.0 'systemctl show DistributedDeviceProtocol.service vmostAuxInUSB12.service vmostAuxInBT.service \
       -p OnFailure -p FailureAction -p StartLimitAction -p WatchdogUSec -p NotifyAccess -p Restart' > units_show.txt
   ssh root@169.254.1.0 'for s in /var/local/data/ResetMgr/CoreDump/*/; do echo "== $s"; ls -la "$s"; done' > coredump_ls.txt
   ```
   `ls /opt/app/usr/MediaPlayer/bin` first if the paths differ. The 40-byte `Coredump_info` files may be read only with the owner's OK.
7. **Pull everything:**
   - `/tmp/entry-carplay-service.log`
   - `/var/local/data/CarPlay/app.log`
   - `last_run.txt`
   - `/tmp/v12_*`
   - `/tmp/v12_revert.tar.gz`
   - `/tmp/Mediaplayer/*_DDPS_*.txt` and `*_USBC_*.txt` (tail 2000 lines each)
   - `ls -ln /dev/bus/usb/003/`
   - CoreDump listing
8. **Rollback** (rw remount):
   - `cp /var/local/data/CarPlay/carplayd.alpha9 /opt/carplay/carplayd`
   - `cp /var/local/data/CarPlay/99-ipod_entrycarplay-usbcfg.rules.alpha9 /etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules`
   - `udevadm control --reload-rules`
   - Or keep alpha.10 with `usb_own_isolate=0` (and `ddp_handoff=1` for the old wired flow).
   - `rm -f /run/entry-carplayd-usbown` is always safe.

### 22. Visit 12 Results & Visit 13 Runbook — physical USB link drops, fast re-attach, configurable charging current

**Visit 12 (alpha.10, `ec733c3`, same 2017 F20 `HU_ENTRYNAV2`, `/etc/version` `202402191339`; Test 1 = `ddp_handoff=0`, `detach_usbfs_driver=0`, `usb_own_isolate=1`, `audio_output=bluetooth`):**
1. **Path A worked on the car.**
   - Every Apple node carplayd opened was `0600 0:0` (e.g. `usbown: /dev/bus/usb/003/080 (6 configs): node 0600 0:0 -> isolated`).
   - DDPServer (pid 579, alive the whole time) only got `Failed to open '/dev/bus/usb/003/098' for RW (error: 13)` / `NmeUSBDevicesCache … unaccessible` while it polled. It never touched the phone.
   - No usbfs claim, no detach, no ResetMgr reset, and BMW Bluetooth audio kept playing (DDPServer's `NmeIAPDBusEntryEvoAudio` trace streamed samples throughout).
2. **The shared `/dev/i2c-0` MFi bus worked with DDPServer running.** Examples: `certificate read succeeded after 9 NACK/busy retries … in 765 ms`, `challenge signing succeeded after 5 NACK/busy retries (last errno 121) in 338 ms`.
3. **Wired CarPlay, the iDrive knob and Bluetooth speaker audio all worked together for 175.8 s** (394 → 570 s): 2287 H.264 frames, 0 dropped, 21944 NCM frames, 0 NCM errors, 0 head-unit resets. CarPlay was active again from 683 s until STOP at about 707 s.
4. **vMOST probe (`v12_vmost_errorack.txt`):**
   - `0x31A` → `ErrorAck payload a51d0701031a (SenderHandle 0xa51d; ErrorCode 0x07 parameter not available; ErrorInfo 01031a)`: parameter #1, connection `0x031A`, does not exist in this car's audio manager.
   - `0x315` → no answer in 12 s (`0 unrelated vMOST messages received`).
   - So on this uncoded F20, the permanent audio architecture is `audio_output=bluetooth` with DDPServer alive.
5. **The 570 s drop and the startup "flicker" are physical USB link failures, not BMW software or carplayd.** Clock alignment: dmesg ≈ carplayd log + 0.75–0.85 s, and DDPServer's `/tmp/Mediaplayer` traces use the dmesg clock (DDPS `643.976 Failed to open '/dev/bus/usb/003/111' (error: 2)` ↔ dmesg `643.918 USB disconnect, device number 111`).
   - **570 s:**
     - The session was healthy up to the last `/feedback` at 569.38. Then came `570.021 NCM Bulk IN URB status=-71` ×3 (EPROTO at the link layer), then dmesg `570.870 USB disconnect, device number 80`.
     - After that dmesg shows `Device not responding to set address` / `device not accepting address 83/85/89, error -71` and `device descriptor read/8, error -71`, and phones that did enumerate dropped off again within 20–700 ms, until about 654 s.
     - carplayd issued nothing unusual before the `-71`.
     - Excluded:
       - there is no `reset high-speed USB device` line after boot (no port reset by anyone)
       - there is no xhci/dwc3 teardown or role-switch message (no OTG mode change)
       - DDPServer could not open the node
   - **Startup (328–394 s):** the same `error -71` address failures appear **at 328–330 s, before carplayd started (335.9 s)** and before any iAP2 power negotiation, and again at 341 s and 391 s.
     - Sessions were cut by `USB device removed` at 350.4 s (54 frames) and 384.0 s (959 frames). Attempts were lost at 354.8 s and 388.4 s (`USB device removed`) and 390.7 s (`bridge disconnected before session ready`).
     - The iDrive flicker in `app.log` (`CarPlay stepped aside: event 50 -> iDrive main menu` / `CarPlay comes up`) is the hold machine following those session ends.
   - **`/sys/kernel/debug/48890000.usb/mode`:** DDPServer's `NmeIAPOTG` transport is configured with `otg_driver = /sys/kernel/debug/48890000.usb/mode`. Its trace only shows the config dump (`Create(...)`, after the drop) and no write, and dmesg shows no role switch. The DDPS tails cover 621 s, 643–645 s and 705–707 s only, so a capture of the 570 s window is still missing (alpha.11 probe: `otg=` column + `drops.txt`).
   - Which physical part fails (cable, connector, port power, or the phone's USB side) cannot be told from the logs.
6. **Recovery was slow.** The retry backoff waited 16 s and then 30 s (627 → 648 → 683 s) while the phone re-enumerated many times, so CarPlay was gone for about 113 s after the 570 s drop. One misleading line: `kernel configuration 6 was reverted to 6 by another agent` at 351.8 s (sysfs still said 6, interface 6.0 had vanished mid-drop).

**Changes in alpha.11:**
- **Bus-level drop-offs no longer use up the wired give-up.**
  - Teardown reasons `consecutive USB URB errors`, `the iPhone left the bus` and `disconnected before session ready` (`CarPlayConnectivity::isWiredBusDropReason`) use their own backoff: 1 s, 2 s, 4 s, then capped at 5 s, unlimited.
  - Log line: `wired USB link drop-off #N (bus-level, not counted toward the 8-attempt give-up; k/8 used): retry in N ms or as soon as the iPhone re-enumerates`.
  - Protocol failures keep the 1 s … 30 s / 8-attempt give-up. The short-session AirPlay cap still applies to sessions that end on their own.
  - A switch that loses the device is now reported as `USB SET_CONFIGURATION(6) lost: the iPhone left the bus`.
- **Fast re-attach** (`wired_fast_reattach=1` default):
  - While a retry timer is pending, carplayd reads `/sys/bus/usb/devices/<port>/{idVendor,busnum,devnum,removable}` every 250 ms. It never opens a node.
  - When a **new** Apple device instance appears (a different devnum, or a device after an empty reading), it retries at once, at most once per second.
  - Log line: `wired fast re-attach: new Apple USB device 3-1@3/83 (was 3-1@3/80); retrying now instead of waiting for the backoff timer`.
- **`wired_available_current_ma`** (`carplay.conf`, 500..2400, default 2400, unchanged): the current offered to the iPhone in the iAP2 PowerSourceUpdate.
  - Logged at start (`wired iAP2 PowerSourceUpdate: N mA available …`).
  - Shown in `--compat` (`config` line `wired_current_ma=N fast_reattach=0|1`).
- **`usb_host`:** a configuration whose interfaces vanish while sysfs still says 6 is logged as `configuration 6 lost interfaces … the iPhone is dropping off the bus, not a configuration revert`, and counts as a bus drop-off.
- **`usb_revert_probe.sh`:**
  - `static.txt` lists `/sys/kernel/debug/48890000.usb/mode` (`ls -la` + content).
  - Samples carry `otg=<mode>` (shell builtin read, no fork).
  - Each time the Apple device disappears, `drops.txt` gets the OTG mode plus the last 80 lines of every `/tmp/Mediaplayer/*_DDPS_*` and `*_USBC_*` trace (≤ 10 captures).
  - The header documents the dmesg/carplayd clock offset.
- Unchanged: `libEntryCarPlay.so` (byte-identical to alpha.6–10) and `99-ipod_entrycarplay-usbcfg.rules` (identical to alpha.10). **Visit 13 only hot-swaps `/opt/carplay/carplayd`.**

**Visit 13 Runbook (English).** Package: the `EntryNav2-CarPlay-visit13/` folder (`carplay-visit.tar.gz`, standalone `carplayd`, each with a `.sha256`, plus `BUILD_INFO.txt`).
- On the laptop:
  - `sha256sum -c carplay-visit.tar.gz.sha256 carplayd.sha256`
  - inside `carplay-visit/`: `sha256sum -c SHA256SUMS`
- No reboot.

0. **Before anything:** `ssh root@169.254.1.0 'cat /etc/version; uptime; ls /var/local/data/ResetMgr/CoreDump/; pidof DDPServer vmostAuxInBT vmostAuxInUSB; md5sum /etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules; ls -la /sys/kernel/debug/48890000.usb/mode; cat /sys/kernel/debug/48890000.usb/mode'`. The rule md5 must be alpha.10's `3565a6e7ad37b20f52d662e38ad7eb74`.
1. **Hot-swap carplayd:**
   ```sh
   scp carplayd root@169.254.1.0:/tmp/carplayd.alpha11
   ssh root@169.254.1.0 'mkdir -p /tmp/carplay-stage' && scp -r carplay-visit/probe root@169.254.1.0:/tmp/carplay-stage/
   ssh root@169.254.1.0 '
     sha256sum /tmp/carplayd.alpha11
     mount -o remount,rw /
     cp -p /opt/carplay/carplayd /var/local/data/CarPlay/carplayd.alpha10
     cp /tmp/carplayd.alpha11 /opt/carplay/carplayd && chmod 0755 /opt/carplay/carplayd
     sync; mount -o remount,ro /; grep " / " /proc/mounts
     LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib /opt/carplay/carplayd --compat --wired | grep -E "config|usb_own|mfi"'
   ```
   `config` must show `usb_own_isolate=1 … wired_current_ma=2400 fast_reattach=1`.
2. **`carplay.conf`:** the Visit 12 Test 1 file (`ddp_handoff=0`, `detach_usbfs_driver=0`, `usb_own_isolate=1`, `audio_output=bluetooth`, `mfi_i2c=/dev/i2c-0:0x10`) plus `wired_fast_reattach=1`.
3. **Captures for every test (separate SSH sessions):**
   - `dmesg -w > /tmp/v13_dmesg.txt`
   - `sh /tmp/carplay-stage/probe/usb_revert_probe.sh --duration 300 --out-dir /tmp/v13_revert` (restart it for each test)
   - the 30 s watch loop from §21 step 3
4. **Test A — physical A/B (the main question):** run each variant for ≥ 10 min of CarPlay with music on BT, and note the cable/port/phone-charge state in the notes.
   - **A1:** the Visit 12 cable and port, unchanged (baseline).
   - **A2:** a short, known-good original Apple Lightning cable, same port.
   - **A3:** the other USB port of the car, if fitted (front armrest / centre console), with the best cable.
   - **Metrics per variant:**
     - `grep -c "error -71" /tmp/v13_dmesg.txt`
     - `grep -c "USB disconnect" /tmp/v13_dmesg.txt`
     - `grep -E "link drop-off|fast re-attach|-> active_session" /tmp/entry-carplay-service.log`
5. **Test B — charging-current A/B (only if A1–A3 still show `-71`):**
   - Use the best cable/port from Test A with `wired_available_current_ma=1000`, then `500`, ≥ 10 min each. Restart CarPlay from iDrive after each change; `--compat` must show the value.
   - Compare the same metrics. If `-71` disappears at lower current, the port sags under 2.4 A charging load.
6. **Test C — fast re-attach:**
   - During a session, unplug the cable, wait 3 s, plug it back. Expected: `fast re-attach: new Apple USB device …` within ~1 s of the dmesg `New USB device found`, then CarPlay back without waiting out a timer.
   - Repeat 3×. `wired USB bridge gave up` must not appear for drop-offs.
7. **Test D — stability:** the best combination for ≥ 20 min. Expected:
   - DDPServer pid unchanged, 0 new CoreDump slots, BT audio throughout
   - STOP gives the phone back: `usbown: removed hold flag`, `USBDEVFS_RESET issued`
   - then switch to Android Auto and back to CarPlay **without a reboot**
8. **Pull everything:**
   - `/tmp/entry-carplay-service.log`
   - `/var/local/data/CarPlay/app.log`
   - `last_run.txt`
   - `/tmp/v13_*`
   - `/tmp/v13_revert.tar.gz` (incl. `drops.txt`)
   - `/tmp/Mediaplayer/*_DDPS_*` / `*_USBC_*` tails
   - the CoreDump listing
   - the per-test notes (cable, port, current)
9. **Rollback:**
   - `cp /var/local/data/CarPlay/carplayd.alpha10 /opt/carplay/carplayd` (rw remount)
   - or keep alpha.11 with `wired_fast_reattach=0` / `wired_available_current_ma=2400`
