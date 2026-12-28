#include "../../include/libkirlangic.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    kl_ayarlar ayar;
    memset(&ayar, 0, sizeof(ayar));
    ayar.header.abi_version = KL_ABI_VERSION;
    ayar.header.struct_size = sizeof(ayar);
    ayar.yetenek_maskesi = KL_YETENEK_Y0 | KL_YETENEK_Y1 | KL_YETENEK_Y3 | KL_YETENEK_A4_EVICT;
    ayar.max_surec = 64;
    ayar.max_sekme = 64;

    kl_context *ctx = NULL;
    assert(kl_baslat(&ayar, &ctx) == KL_OK);

    kl_sistem_durumu sys;
    memset(&sys, 0, sizeof(sys));
    sys.saat_ms = 2000000;
    sys.gecerlilik_maskesi = KL_SYS_GECERLI_MEM | KL_SYS_GECERLI_PSI_SOME;
    sys.mem_total_kib = 4000000;
    sys.mem_available_kib = 400000; /* %10 -> KRITIK */

    kl_surec_dugumu surecler[2];
    memset(surecler, 0, sizeof(surecler));
    surecler[0].pid = 101;
    surecler[0].nesil_id = 1;
    surecler[0].smaps_gecerli = 0; /* smaps hedef listesine girmeli */
    surecler[1].pid = 202;
    surecler[1].nesil_id = 2;
    surecler[1].smaps_gecerli = 1;
    surecler[1].smaps_yas_ms = 1000;

    kl_sekme_dugumu sekmeler[2];
    memset(sekmeler, 0, sizeof(sekmeler));
    /* Odaktaki sekme: TARAYICI_KESIN korumali */
    sekmeler[0].sekme_id = 1;
    sekmeler[0].pid = 101;
    sekmeler[0].nesil_id = 1;
    sekmeler[0].yurutme_profili = KL_YURUTME_Y3_TAM_WEBKIT;
    sekmeler[0].koruma_kesin_maskesi = KL_KORUMA_KESIN_ODAK;
    sekmeler[0].son_etkilesim_ms = 0;
    /* Arka plan sekme: korumasiz, tahliye adayi */
    sekmeler[1].sekme_id = 2;
    sekmeler[1].pid = 202;
    sekmeler[1].nesil_id = 2;
    sekmeler[1].yurutme_profili = KL_YURUTME_Y3_TAM_WEBKIT;
    sekmeler[1].son_etkilesim_ms = 1000;

    kl_snapshot snap;
    memset(&snap, 0, sizeof(snap));
    snap.header.abi_version = KL_ABI_VERSION;
    snap.header.struct_size = sizeof(snap);
    snap.sistem = &sys;
    snap.surecler = surecler;
    snap.surec_sayisi = 2;
    snap.sekmeler = sekmeler;
    snap.sekme_sayisi = 2;

    uint32_t h_pid[4];
    uint64_t h_gen[4];
    kl_hedef_listesi hedefler = { h_pid, h_gen, 0, 4 };
    kl_karar karar;

    assert(kl_degerlendir(ctx, &snap, &karar, &hedefler, 4) == KL_OK);
    assert(hedefler.sayisi == 1 && hedefler.pidler[0] == 101);
    assert(karar.komut_turu == KL_KOMUT_TAHLIYE_ET);
    assert(karar.hedef_sekme_id == 2);

    assert(kl_komut_sonucu_bildir(ctx, karar.komut_id, KL_SONUC_BASARILI, 2000100) == KL_OK);
    kl_yok_et(ctx);
    printf("libkirlangic birim testi BASARILI.\n");
    return 0;
}
