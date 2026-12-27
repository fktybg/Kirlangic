#ifndef LIBKIRLANGIC_H
#define LIBKIRLANGIC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
    #endif

    #define KL_ABI_VERSION 1u

    typedef struct kl_context kl_context;
    typedef int32_t kl_status;

    enum {
        KL_OK                  = 0,
        KL_ERR_INVALID_ARGUMENT = 1,
        KL_ERR_ABI_MISMATCH    = 2,
        KL_ERR_BUFFER_TOO_SMALL = 3,
        KL_ERR_CAPACITY        = 4,
        KL_ERR_UNKNOWN_COMMAND = 5,
        KL_ERR_INVALID_STATE   = 6
    };

    typedef struct {
        uint32_t abi_version;
        uint32_t struct_size;
    } kl_struct_header;

    /* Yürütme katmanı ekseni (M_HARICI buraya girmez) */
    typedef enum {
        KL_YURUTME_Y0_YEREL_OKUYUCU   = 1,
        KL_YURUTME_Y1_STATIK_GORUNTU  = 2,
        KL_YURUTME_Y2_KISITLI_WEBKIT  = 3,
        KL_YURUTME_Y3_TAM_WEBKIT      = 4
    } kl_yurutme_profili;

    /* Sensör geçerlilik bit maskesi (eksik sensör 0 değil bu maskeyle bildirilir) */
    #define KL_SYS_GECERLI_MEM      (1u << 0)
    #define KL_SYS_GECERLI_SWAP     (1u << 1)
    #define KL_SYS_GECERLI_PSI_SOME (1u << 2)
    #define KL_SYS_GECERLI_PSI_FULL (1u << 3)
    #define KL_SYS_GECERLI_CPU      (1u << 4)
    #define KL_SYS_GECERLI_ZRAM     (1u << 5) /* Yoksa ZRAM_YOK anlamına gelir */

    /* Adaptör yetenek maskesi */
    #define KL_YETENEK_Y0       (1u << 0)
    #define KL_YETENEK_Y1       (1u << 1)
    #define KL_YETENEK_Y2       (1u << 2)
    #define KL_YETENEK_Y3       (1u << 3)
    #define KL_YETENEK_M_HARICI (1u << 4)
    #define KL_YETENEK_A2_FREEZE (1u << 5)
    #define KL_YETENEK_A4_EVICT (1u << 6)

    /* TARAYICI_KESIN koruma maskesi (asla otomatik aşılmaz) */
    #define KL_KORUMA_KESIN_ODAK          (1u << 0)
    #define KL_KORUMA_KESIN_SABIT         (1u << 1)
    #define KL_KORUMA_KESIN_SES_MEDYA     (1u << 2)
    #define KL_KORUMA_KESIN_MIK_KAMERA    (1u << 3)
    #define KL_KORUMA_KESIN_EKRAN_PAYLAS  (1u << 4)
    #define KL_KORUMA_KESIN_INDIRME       (1u << 5)
    #define KL_KORUMA_KESIN_YUKLEME       (1u << 6)
    #define KL_KORUMA_KESIN_KULLANICI     (1u << 7)

    /* SAYFA_IDDIASI koruma maskesi (kritik baskıda ayrı politika ile değerlendirilir) */
    #define KL_KORUMA_IDDIA_BEFOREUNLOAD  (1u << 0)
    #define KL_KORUMA_IDDIA_FORM_DEGISIM  (1u << 1)
    #define KL_KORUMA_IDDIA_GECICI_DURUM  (1u << 2)

    typedef enum {
        KL_KOMUT_YOK                      = 0,
        KL_KOMUT_SOGUT                    = 1,
        KL_KOMUT_ONBELLEK_BUDA            = 2,
        KL_KOMUT_DONDUR                   = 3,
        KL_KOMUT_COZ                      = 4,
        KL_KOMUT_TAHLIYE_ET               = 5,
        KL_KOMUT_STATIK_GORUNTU_OLUSTUR   = 6,
        KL_KOMUT_YURUTME_PROFILI_DEGISTIR = 7,
        KL_KOMUT_MEDYAYI_DEVRET           = 8,
        KL_KOMUT_GERI_DONUSTUR            = 9
    } kl_komut_turu;

    typedef enum {
        KL_SONUC_BASARILI        = 0,
        KL_SONUC_BASARISIZ       = 1,
        KL_SONUC_IZIN_YOK        = 2,
        KL_SONUC_ZAMANASIMI      = 3,
        KL_SONUC_IPTAL           = 4,
        KL_SONUC_PID_HAYATTA     = 5,
        KL_SONUC_KISMEN_BASARILI = 6
    } kl_komut_sonucu;

    typedef enum {
        KL_OLAY_SUREC_BASLADI               = 1,
        KL_OLAY_SUREC_KAPANDI               = 2,
        KL_OLAY_SUREC_ERISILEMIYOR          = 3,
        KL_OLAY_SUREC_KIMLIGI_DOGRULANAMADI = 4
    } kl_surec_olayi;

    /* CLOCK_MONOTONIC ms; yüzdeler sabit noktalı milli (12500 = %12,5) */
    typedef struct {
        uint64_t saat_ms;
        uint32_t olcum_araligi_ms;
        uint32_t gecerlilik_maskesi; /* KL_SYS_GECERLI_* */
        uint64_t mem_available_kib;
        uint64_t mem_total_kib;
        uint64_t swap_used_kib;
        uint64_t pswpin_delta;
        uint64_t pswpout_delta;
        uint32_t psi_some_avg10_milli;
        uint32_t psi_full_avg10_milli;
        uint64_t psi_some_delta_us;
        uint64_t psi_full_delta_us;
        uint32_t cpu_yuzde_milli;
        uint32_t reserved;
        uint64_t zram_orig_kib;
        uint64_t zram_compr_kib;
        uint64_t zram_mem_used_kib;
    } kl_sistem_durumu;

    typedef struct {
        uint32_t pid;
        uint64_t nesil_id; /* /proc/<pid>/stat starttime veya pidfd eşleniği */
        uint8_t  smaps_gecerli;
        uint8_t  dondurulabilir;
        uint8_t  dondurulmus;
        uint8_t  cgroup_durumu;
        uint64_t private_dirty_kib;
        uint64_t swap_pss_kib;
        uint64_t pss_kib;
        uint64_t taban_private_dirty_kib;
        uint32_t cpu_yuzde_milli;
        uint32_t reserved;
        uint64_t son_olcum_ms;
        uint64_t smaps_yas_ms; /* Genel örnekleme aralığından ayrı */
    } kl_surec_dugumu;

    typedef struct {
        uint64_t sekme_id;
        uint64_t sayfa_id;
        uint32_t pid;
        uint32_t reserved0;
        uint64_t nesil_id;
        kl_yurutme_profili yurutme_profili;
        uint32_t mantiksal_sinif;
        uint32_t durum;
        uint32_t koruma_kesin_maskesi;
        uint32_t koruma_iddia_maskesi;
        uint32_t medya_durum_maskesi;
        uint64_t son_etkilesim_ms;
        uint64_t yeniden_yukleme_ms;
        uint32_t durum_riski;
        uint32_t gozlem_sayisi;
        uint32_t donus_olasiligi_ozeti_milli;
        uint32_t reserved1;
    } kl_sekme_dugumu;

    typedef struct {
        kl_struct_header        header;
        const kl_sistem_durumu *sistem;
        const kl_surec_dugumu  *surecler;
        uint32_t                surec_sayisi;
        uint32_t                reserved;
        const kl_sekme_dugumu  *sekmeler;
        uint32_t                sekme_sayisi;
        uint32_t                reserved2;
    } kl_snapshot;

    typedef struct {
        uint64_t      komut_id;
        kl_komut_turu komut_turu;
        uint32_t      hedef_pid;
        uint64_t      hedef_nesil_id;
        uint64_t      hedef_sekme_id;
        uint32_t      gerekce_kodu;
        uint32_t      reserved;
    } kl_karar;

    typedef struct {
        uint32_t *pidler;
        uint64_t *nesil_idleri;
        uint32_t  sayisi;
        uint32_t  kapasite;
    } kl_hedef_listesi;

    typedef struct {
        kl_struct_header header;
        uint32_t yetenek_maskesi; /* KL_YETENEK_* */
        uint32_t max_surec;
        uint32_t max_sekme;
        uint32_t reserved;
    } kl_ayarlar;

    /* Yaşam döngüsü ve karar API'si (karar döngüsünde dinamik tahsis yoktur) */
    kl_status kl_baslat(const kl_ayarlar *ayar, kl_context **out_ctx);
    void      kl_yok_et(kl_context *ctx);

    kl_status kl_degerlendir(
        kl_context       *ctx,
        const kl_snapshot *snap,
        kl_karar         *out,
        kl_hedef_listesi *out_hedefler,
        uint32_t          hedef_kapasite
    );

    kl_status kl_komut_sonucu_bildir(
        kl_context     *ctx,
        uint64_t        komut_id,
        kl_komut_sonucu sonuc,
        uint64_t        saat_ms
    );

    kl_status kl_surec_olayi_bildir(
        kl_context    *ctx,
        uint32_t       pid,
        uint64_t       nesil_id,
        kl_surec_olayi olay,
        uint64_t       saat_ms
    );

    #ifdef __cplusplus
}
#endif

#endif /* LIBKIRLANGIC_H */
