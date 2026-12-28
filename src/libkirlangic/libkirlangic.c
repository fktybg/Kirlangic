#include "../../include/libkirlangic.h"

#include <stdlib.h>
#include <string.h>

/* Varsayılan eşikler (histerezis: çıkış eşiği giriş eşiğinden büyüktür) */
#define KL_DEFAULT_ENTER_MEM_PCT     20u   /* MemAvailable < %20 ise baskı başlar */
#define KL_DEFAULT_EXIT_MEM_PCT      28u   /* MemAvailable > %28 ise baskı biter */
#define KL_DEFAULT_CRIT_MEM_PCT      12u   /* MemAvailable < %12 ise B1 tahliye */
#define KL_DEFAULT_HOLD_MS           10000u
#define KL_DEFAULT_IDLE_SOGUT_MS     60000u
#define KL_DEFAULT_IDLE_TAHLIYE_MS   1800000u /* 30 dk */
#define KL_DEFAULT_SMAPS_STALE_MS    15000u
#define KL_DEFAULT_PSI_SOME_MILLI    5000u /* %5.0 */

typedef enum {
    KL_BASKI_YOK = 0,
    KL_BASKI_ORTA = 1,   /* B0: Sessizleştir / önbellek buda */
    KL_BASKI_KRITIK = 2  /* B1: Tahliye et */
} kl_baski_seviyesi;

struct kl_context {
    kl_ayarlar        ayar;
    kl_baski_seviyesi baski;
    uint64_t          son_baski_degisim_ms;
    uint64_t          son_komut_id;
    uint64_t          son_komut_ms;
    uint32_t          son_komut_turu;
    uint64_t          son_hedef_sekme_id;
    uint32_t          aktif_komut_var;
    uint64_t          aktif_komut_id;
};

static uint32_t mem_avail_pct(const kl_sistem_durumu *s) {
    if (!s || !(s->gecerlilik_maskesi & KL_SYS_GECERLI_MEM) || s->mem_total_kib == 0) {
        return 100u;
    }
    return (uint32_t)((s->mem_available_kib * 100u) / s->mem_total_kib);
}

static void karar_sifirla(kl_karar *out) {
    memset(out, 0, sizeof(*out));
    out->komut_turu = KL_KOMUT_YOK;
}

static void fill_smaps_targets(
    const kl_snapshot *snap,
    kl_hedef_listesi *out_hedefler,
    uint32_t hedef_kapasite
) {
    if (!out_hedefler || !out_hedefler->pidler || !out_hedefler->nesil_idleri) {
        return;
    }
    uint32_t cap = out_hedefler->kapasite;
    if (hedef_kapasite < cap) cap = hedef_kapasite;
    out_hedefler->sayisi = 0;

    for (uint32_t i = 0; i < snap->surec_sayisi && out_hedefler->sayisi < cap; i++) {
        const kl_surec_dugumu *p = &snap->surecler[i];
        if (!p->smaps_gecerli || p->smaps_yas_ms >= KL_DEFAULT_SMAPS_STALE_MS) {
            uint32_t idx = out_hedefler->sayisi++;
            out_hedefler->pidler[idx] = p->pid;
            out_hedefler->nesil_idleri[idx] = p->nesil_id;
        }
    }
}

kl_status kl_baslat(const kl_ayarlar *ayar, kl_context **out_ctx) {
    if (!ayar || !out_ctx) return KL_ERR_INVALID_ARGUMENT;
    if (ayar->header.abi_version != KL_ABI_VERSION ||
        ayar->header.struct_size < sizeof(kl_ayarlar)) {
        return KL_ERR_ABI_MISMATCH;
    }

    kl_context *ctx = (kl_context *)calloc(1, sizeof(*ctx));
    if (!ctx) return KL_ERR_CAPACITY;
    ctx->ayar = *ayar;
    ctx->baski = KL_BASKI_YOK;
    *out_ctx = ctx;
    return KL_OK;
}

void kl_yok_et(kl_context *ctx) {
    free(ctx);
}

kl_status kl_degerlendir(
    kl_context        *ctx,
    const kl_snapshot *snap,
    kl_karar          *out,
    kl_hedef_listesi  *out_hedefler,
    uint32_t           hedef_kapasite
) {
    if (!ctx || !snap || !out || !snap->sistem) return KL_ERR_INVALID_ARGUMENT;
    if (snap->header.abi_version != KL_ABI_VERSION ||
        snap->header.struct_size < sizeof(kl_snapshot)) {
        return KL_ERR_ABI_MISMATCH;
    }

    karar_sifirla(out);
    fill_smaps_targets(snap, out_hedefler, hedef_kapasite);

    const kl_sistem_durumu *sys = snap->sistem;
    uint64_t now = sys->saat_ms;
    uint32_t pct = mem_avail_pct(sys);
    int psi_yuksek = ((sys->gecerlilik_maskesi & KL_SYS_GECERLI_PSI_SOME) &&
                      sys->psi_some_avg10_milli >= KL_DEFAULT_PSI_SOME_MILLI);

    /* Histerezis + minimum tutma süresi */
    kl_baski_seviyesi yeni = ctx->baski;
    if (pct <= KL_DEFAULT_CRIT_MEM_PCT) {
        yeni = KL_BASKI_KRITIK;
    } else if (pct <= KL_DEFAULT_ENTER_MEM_PCT || psi_yuksek) {
        if (yeni < KL_BASKI_ORTA) yeni = KL_BASKI_ORTA;
    } else if (pct >= KL_DEFAULT_EXIT_MEM_PCT && !psi_yuksek) {
        yeni = KL_BASKI_YOK;
    }

    if (yeni != ctx->baski) {
        if (yeni > ctx->baski || (now - ctx->son_baski_degisim_ms) >= KL_DEFAULT_HOLD_MS) {
            ctx->baski = yeni;
            ctx->son_baski_degisim_ms = now;
        }
    }

    if (ctx->baski == KL_BASKI_YOK || ctx->aktif_komut_var) {
        return KL_OK;
    }

    /* En uzun süredir etkileşim almamış, kesin korumasız sekmeyi seç */
    int secilen = -1;
    uint64_t en_eski_ms = UINT64_MAX;
    kl_komut_turu onerilen = KL_KOMUT_YOK;

    for (uint32_t i = 0; i < snap->sekme_sayisi; i++) {
        const kl_sekme_dugumu *t = &snap->sekmeler[i];
        /* TARAYICI_KESIN maskesi asla otomatik aşılmaz */
        if (t->koruma_kesin_maskesi != 0) continue;
        /* Zaten Y1 statik görüntü olan sekmeye yeniden işlem yapılmaz */
        if (t->yurutme_profili == KL_YURUTME_Y1_STATIK_GORUNTU) continue;
        /* SAYFA_IDDIASI olan sekme normalde korunur */
        if (t->koruma_iddia_maskesi != 0) continue;

        uint64_t bos_ms = (now >= t->son_etkilesim_ms) ? (now - t->son_etkilesim_ms) : 0;
        if (ctx->baski == KL_BASKI_KRITIK && (ctx->ayar.yetenek_maskesi & KL_YETENEK_A4_EVICT)) {
            if (bos_ms >= KL_DEFAULT_IDLE_TAHLIYE_MS || t->yurutme_profili == KL_YURUTME_Y3_TAM_WEBKIT) {
                if (t->son_etkilesim_ms < en_eski_ms) {
                    en_eski_ms = t->son_etkilesim_ms;
                    secilen = (int)i;
                    onerilen = KL_KOMUT_TAHLIYE_ET;
                }
            }
        } else if (bos_ms >= KL_DEFAULT_IDLE_SOGUT_MS) {
            if (t->son_etkilesim_ms < en_eski_ms) {
                en_eski_ms = t->son_etkilesim_ms;
                secilen = (int)i;
                onerilen = (t->yurutme_profili == KL_YURUTME_Y3_TAM_WEBKIT)
                               ? KL_KOMUT_ONBELLEK_BUDA
                               : KL_KOMUT_SOGUT;
            }
        }
    }

    if (secilen >= 0 && onerilen != KL_KOMUT_YOK) {
        const kl_sekme_dugumu *t = &snap->sekmeler[secilen];
        out->komut_id = ++ctx->son_komut_id;
        out->komut_turu = onerilen;
        out->hedef_pid = t->pid;
        out->hedef_nesil_id = t->nesil_id;
        out->hedef_sekme_id = t->sekme_id;
        out->gerekce_kodu = (uint32_t)ctx->baski;

        ctx->aktif_komut_var = 1;
        ctx->aktif_komut_id = out->komut_id;
        ctx->son_komut_ms = now;
        ctx->son_komut_turu = (uint32_t)onerilen;
        ctx->son_hedef_sekme_id = t->sekme_id;
    }

    return KL_OK;
}

kl_status kl_komut_sonucu_bildir(
    kl_context      *ctx,
    uint64_t         komut_id,
    kl_komut_sonucu  sonuc,
    uint64_t         saat_ms
) {
    (void)sonuc;
    (void)saat_ms;
    if (!ctx) return KL_ERR_INVALID_ARGUMENT;
    if (ctx->aktif_komut_var && ctx->aktif_komut_id == komut_id) {
        ctx->aktif_komut_var = 0;
        ctx->aktif_komut_id = 0;
    }
    return KL_OK;
}

kl_status kl_surec_olayi_bildir(
    kl_context     *ctx,
    uint32_t        pid,
    uint64_t        nesil_id,
    kl_surec_olayi  olay,
    uint64_t        saat_ms
) {
    (void)pid;
    (void)nesil_id;
    (void)olay;
    (void)saat_ms;
    if (!ctx) return KL_ERR_INVALID_ARGUMENT;
    return KL_OK;
}
