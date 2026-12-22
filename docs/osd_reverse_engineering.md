# Reverse Engineering de l'OSD Matériel Anyka AK3918AV130

Ce document consigne l'analyse complète, les preuves d'adresses d'instructions, la reconstitution exacte des structures C, des commandes ioctl et de la gestion de la mémoire DMA pour l'incrustation vidéo matérielle (On-Screen Display - OSD) sur le SoC Anyka AK3918AV130.

---

## 1. Architecture Matérielle de l'OSD

### 1.1 Emplacement dans le Pipeline Vidéo

Sur l'Anyka AK3918AV130, l'OSD n'est pas réalisé par réencodage logiciel (CPU), ni par manipulation des frames vidéo complètes 1080p en mémoire.
Il est pris en charge par le bloc matériel **Post-Processing (PP)** intégré au sous-système ISP / VPSS :

```
[Capteur CMOS GC20C3] (MIPI/DVP)
        │
        ▼
[Pipeline ISP (ak_isp.ko)] ──> 24 Modules (BLC, LSC, CCM, Gamma, etc.)
        │
        ▼
[Sous-système Post-Processing (PP)] <── DMA Bitmap OSD (1-bpp, 2-bpp ou 4-bpp)
  • Incrustation alpha matérielle       <── Table de palette YUV + Alpha (16 couleurs)
  • Jusqu'à 4 régions indépendantes
        │
        ▼
[Canaux Video Input (ak_vi.ko)] (NV12)
        │
        ▼
[Encodeur Matériel VENC (ak_venc.ko)] ──> Flux H.264 Main Profile
        │
        ▼
[Serveur RTSP / Réseau]
```

**Avantages majeurs :**
1. **Zéro charge CPU lors du streaming :** Le CPU se contente d'écrire une petite texture (quelques kilo-octets) une fois par seconde en mémoire DMA.
2. **Encodage direct :** L'OSD est fusionné dans les plans Y/UV avant que les frames n'atteignent l'encodeur H.264. Le flux RTSP contient donc nativement la date et l'heure.
3. **Incrustation matérielle sans clignotement :** Utilisation d'un triple buffering DMA géré par le matériel PP.

---

## 2. Commandes Ioctl et Sous-Commandes Confirmées

### 2.1 Tunnel Ioctl Principal

Toutes les commandes OSD utilisateur transitent par le point d'entrée unique de l'ISP (`/dev/isp-param-0`) via la commande ioctl standard :
- **Ioctl Code :** `0xc0cc5616` (`_IOWR('V', 0x16, struct isp_cmd_wrapper)`)
- **Structure du Wrapper (204 octets) :**
  ```c
  struct isp_cmd_wrapper {
      int   flag;         /* Toujours 1 */
      int   inner_cmd;    /* 0x4004496d (ISP_INNER_OSD_USER_PARAMS) */
      void *payload;      /* Pointeur vers la structure OSD (132 octets) */
      char  padding[192]; /* Rembourrage à zéro */
  } __attribute__((packed));
  ```

**Preuve d'assemblage (`pp_set_osd_ioctl` @ `0x00145ef8` dans `anyka_ipc`) :**
- `0x145f10`: `mov r2, #204` (0xcc octets)
- `0x145f1c`: appel de `memset(&wrapper, 0, 204)`
- `0x145f68`: `mov ip, #1` -> `wrapper.flag = 1`
- `0x145f80`: `str r5, [sp, #8]` -> `wrapper.inner_cmd = 0x4004496d`
- `0x145f6c`: `str r4, [sp, #12]` -> `wrapper.payload = payload` (pointeur de 132 octets)
- `0x145f78`: `ldr r1, =0xc0cc5616`
- `0x145f88`: `blx ioctl(g_isp_fd, 0xc0cc5616, &wrapper)`

---

### 2.2 Sous-Commandes OSD (`inner_cmd` 0x4004496d)

La charge utile (`payload`) transmise au noyau est une structure fixe de **132 octets** (`0x84` octets). Le premier mot (`uint32_t cmd`) sélectionne l'action.

Le dispatching noyau dans `ak_isp.ko` (`isp_param_file_open` @ `0x00010264` à `0x00010378`) traite les sous-commandes suivantes :

| Commande Hex | Userspace ID | Fonction Kernel Associée | Description |
|---|---|---|---|
| `0x4005490a` | `1` | `node_pp_set_osd_mask_color_table_attr` | Configure la palette de 16 couleurs matérielle (YUV + Alpha). |
| `0x40045003` | `2` | `node_pp_set_osd_ctrl` | Configure une région OSD (taille, coordonnées, format bpp, alpha, buffers DMA). |
| `0x40045004` | `5` | `node_pp_set_osd_buf` | Active / bascule le buffer DMA affiché par le hardware. |
| `0x80045005` | `4` | `node_pp_get_osd_buf` | Interroge l'adresse du buffer DMA actif. |
| `0x80045006` | `3` | `pp_get_chn_osd_ctrl` | Interroge la configuration d'une région OSD. |

**Preuves d'assemblage dans le noyau (`ak_isp.ko`) :**
1. **Copie depuis l'espace utilisateur :**
   - `0x10298`: `mov r2, #132` (taille 132 octets)
   - `0x102a4`: `bl arm_copy_from_user`
2. **Dispatch des commandes :**
   - `0x102ec`: `cmp r3, #0x40045003` (fe18) -> saut `0x1093c` qui appelle `node_pp_set_osd_ctrl` (@ `0x1f178`).
   - `0x102fc`: `cmp r3, #0x80045005` -> saut `0x10974` qui appelle `node_pp_get_osd_buf` (@ `0x1f44c`).
   - `0x10328`: `cmp r3, #0x40045004` (fe20) -> saut `0x10958` qui appelle `node_pp_set_osd_buf` (@ `0x1f30c`).
   - `0x10348`: `cmp r3, #0x4005490a` -> saut `0x10398` qui appelle `node_pp_set_osd_mask_color_table_attr` (@ `0x1f53c`).

---

## 3. Reconstitution Précise des Structures (132 octets)

### 3.1 Structure 1 : Configuration Palette de Couleurs (`0x4005490a`)

Le noyau attend une table de 16 couleurs à l'offset `+0x04` de la structure, et un type de table à l'offset `+0x54` (`table_type = 0` pour l'OSD).

```c
struct ak_osd_palette_req {
    uint32_t cmd;               /* +0x00: 0x4005490a (ISP_INNER_OSD_SET_PALETTE) */
    uint32_t colors[16];        /* +0x04..+0x43: 16 entrées de couleur codées sur 32 bits */
    uint8_t  reserved0[16];     /* +0x44..+0x53: 0 */
    uint32_t table_type;        /* +0x54: 0 = Palette OSD (1 = masque, 2 = bordure) */
    uint8_t  reserved1[44];     /* +0x58..+0x83: rembourrage à 132 octets */
} __attribute__((packed));
```

#### Format d'un mot de couleur 32 bits dans `colors[i]`
Preuve dans `node_pp_set_osd_mask_color_table_attr.asm` (lignes 26-33) et `pp_set_palette.asm` (lignes 14-43) :
- **Bits 0..7 :** Composante `Y` (Luma, 0..255)
- **Bits 8..15 :** Composante `U` (Cb, 0..255, 128 = neutre)
- **Bits 16..23 :** Composante `V` (Cr, 0..255, 128 = neutre)
- **Bits 24..31 :** Composante `Alpha` (0 = transparent, 255 = 100% opaque)

**Exemples de couleurs pré-calculées :**
- Transparent : `(0 << 24) | (128 << 16) | (128 << 8) | 0` = `0x00808000`
- Blanc opaque : `(255 << 24) | (128 << 16) | (128 << 8) | 235` = `0xff8080eb`
- Noir opaque : `(255 << 24) | (128 << 16) | (128 << 8) | 16` = `0xff808010`

---

### 3.2 Structure 2 : Configuration Région OSD (`0x40045003`)

Preuve dans `node_pp_set_osd_ctrl.asm` (lignes 32-65) :

```c
struct ak_osd_ctrl_req {
    uint32_t cmd;               /* +0x00: 0x40045003 (ISP_INNER_OSD_SET_CTRL) */
    uint32_t channel_id;        /* +0x04: 0 = Main channel (1080p), 1 = Sub channel */
    uint32_t region_id;         /* +0x08: 0..3 (jusqu'à 4 régions indépendantes) */
    uint32_t enable;            /* +0x0c: 1 = affichage activé, 0 = désactivé */
    uint32_t total_buf_size;    /* +0x10: taille totale du buffer = 3 * slice_size */
    uint16_t start_x;           /* +0x14: offset horizontal en pixels (multiple de 2) */
    uint16_t start_y;           /* +0x16: offset vertical en pixels (multiple de 2) */
    uint16_t width;             /* +0x18: largeur en pixels (multiple de 16) */
    uint16_t height;            /* +0x1a: hauteur en pixels (multiple de 2) */
    uint32_t alpha;             /* +0x1c: transparence matérielle (0..15, 15 = 100% opaque) */
    uint16_t color_format;      /* +0x20: 0 = 1-bpp (2 coul.), 1 = 2-bpp (4 coul.), 2 = 4-bpp (16 coul.) */
    uint16_t reserved0;         /* +0x22: 0 */
    uint32_t paddr0;            /* +0x24: adresse physique DMA du buffer 0 (ping) */
    uint32_t paddr1;            /* +0x28: adresse physique DMA du buffer 1 (pong) */
    uint8_t  padding[88];       /* +0x2c..+0x83: rembourrage à 132 octets */
} __attribute__((packed));
```

**Note sur la division par 3 :**
Dans `node_pp_set_osd_ctrl.asm` (lignes 38-42) :
```arm
1f1ec: ldr r2, [r4, #12]          ; charge total_buf_size
1f1f0: ldr r3, =0xaaaaaaab        ; constante multiplicatrice pour division par 3
1f1f4: umull r1, r2, r3, r2
1f1f8: lsr r2, r2, #1             ; r2 = total_buf_size / 3 (slice_size)
```
Le noyau divise automatiquement `total_buf_size` par 3 pour connaître la taille de chaque sous-buffer de la boucle triple-buffering.

---

### 3.3 Structure 3 : Bascule / Affichage de Buffer (`0x40045004`)

Preuve dans `node_pp_set_osd_buf.asm` (lignes 36-41) :
Le handler lit uniquement `channel_id` (r6 + 0), `region_id` (r6 + 4) et `paddr` (r6 + 32). Les 24 octets intermédiaires sont réservés.

```c
struct ak_osd_buf_req {
    uint32_t cmd;               /* +0x00: 0x40045004 (ISP_INNER_OSD_SET_BUF) */
    uint32_t channel_id;        /* +0x04: 0 = Main, 1 = Sub (lu à r6 + 0) */
    uint32_t region_id;         /* +0x08: 0..3 (lu à r6 + 4) */
    uint8_t  _pad0[24];         /* +0x0c..+0x23: non accédé par le handler */
    uint32_t paddr;             /* +0x24: adresse physique DMA du buffer actif (lu à r6 + 32) */
    uint8_t  _pad1[92];         /* +0x28..+0x83: rembourrage à 132 octets */
} __attribute__((packed));
```

---

### 3.4 Tableaux Comparatifs des Offsets ABI (Instructions ARM Réelles)

Le dispatcher dans `ak_isp.ko` (@ `0x10298` et `0x1093c..0x10968`) copie 132 octets depuis l'espace utilisateur sur sa pile (`fp - 176`), lit `cmd` à `+0x00`, puis appelle les handlers en leur passant un pointeur décalé de 4 octets (`sub r1, fp, #172`, soit `payload + 4`).

#### Tableau A : `node_pp_set_osd_ctrl` (@ `0x1f178`, Commande `0x40045003`)
Pointeur reçu dans `r4` = `payload + 4`.

| Adresse ARM | Instruction ASM | Offset lu relatif à `r4` | Offset absolu dans `payload` userspace | Type C & Alignement | Rôle / Signification |
|---|---|---|---|---|---|
| `0x1f1d4` | `ldr r3, [r4]` | `+0x00` | **`+0x04`** | `uint32_t` | `channel_id` (0=Main 1080p, 1=Sub) |
| `0x1f1dc` | `ldr r3, [r4, #4]` | `+0x04` | **`+0x08`** | `uint32_t` | `region_id` (0..3) |
| `0x1f1e4` | `ldr r3, [r4, #8]` | `+0x08` | **`+0x0c`** | `uint32_t` | `enable` (1=actif, 0=inactif) |
| `0x1f1ec` | `ldr r2, [r4, #12]` | `+0x0c` | **`+0x10`** | `uint32_t` | `total_buf_size` (divisé par 3) |
| `0x1f210` | `ldrh r3, [r4, #16]` | `+0x10` | **`+0x14`** | `uint16_t` | `start_x` (multiple de 2) |
| `0x1f218` | `ldrh r3, [r4, #18]` | `+0x12` | **`+0x16`** | `uint16_t` | `start_y` (multiple de 2) |
| `0x1f220` | `ldrh r3, [r4, #20]` | `+0x14` | **`+0x18`** | `uint16_t` | `width` (multiple de 16) |
| `0x1f22c` | `ldrh r1, [r4, #22]` | `+0x16` | **`+0x1a`** | `uint16_t` | `height` (multiple de 2) |
| `0x1f200` | `ldr r3, [r4, #24]` | `+0x18` | **`+0x1c`** | `uint32_t` | `alpha` (registre 4-bit, 0..15) |
| `0x1f208` | `ldrh r0, [r4, #28]` | `+0x1c` | **`+0x20`** | `uint16_t` | `color_format` (0=1bpp, 1=2bpp, 2=4bpp) |
| — | *(padding 2 B)* | `+0x1e` | **`+0x22`** | `uint16_t` | `_reserved` (aligne paddr0 sur 4 B) |
| `0x1f248` | `ldr r0, [r4, #32]` | `+0x20` | **`+0x24`** | `uint32_t` | `paddr0` (DMA buffer 0) |
| `0x1f250` | `ldr r1, [r4, #36]` | `+0x24` | **`+0x28`** | `uint32_t` | `paddr1` (DMA buffer 1) |
| — | *(padding kernel)* | `+0x28..+0x7f` | **`+0x2c..+0x83`** | `uint8_t[88]` | Remplissage à 132 octets |

#### Tableau B : `node_pp_set_osd_buf` (@ `0x1f30c`, Commande `0x40045004`)
Pointeur reçu dans `r6` = `payload + 4`.

| Adresse ARM | Instruction ASM | Offset lu relatif à `r6` | Offset absolu dans `payload` userspace | Type C & Alignement | Rôle / Signification |
|---|---|---|---|---|---|
| `0x1f374` | `ldr r2, [r6]` | `+0x00` | **`+0x04`** | `uint32_t` | `channel_id` (0=Main, 1=Sub) |
| `0x1f37c` | `ldr r3, [r6, #4]` | `+0x04` | **`+0x08`** | `uint32_t` | `region_id` (0..3) |
| — | *(non accédé)* | `+0x08..+0x1f` | **`+0x0c..+0x23`** | `uint8_t[24]` | 24 octets réservés |
| `0x1f384` | `ldr r1, [r6, #32]` | `+0x20` | **`+0x24`** | `uint32_t` | `paddr` (adresse physique du buffer à afficher) |
| — | *(padding kernel)* | `+0x24..+0x7f` | **`+0x28..+0x83`** | `uint8_t[92]` | Remplissage à 132 octets |

---

## 4. Mécanisme d'Allocation DMA et Résolution d'Adresse Physique

### 4.1 L'Allocateur Matériel ION (`/dev/ion`)

Le reverse engineering de `anyka_ipc` (`ak_mem_dma_alloc_` @ `0x001e121c`, `ion_alloc` @ `0x001df7fc` et `osal_dma_mem_alloc` @ `0x001e5c58`) démontre que le SoC utilise le sous-système **ION** du noyau Linux (`ak_ion.ko`).

Pour l'Anyka AK3918AV130, la structure standard `ion_allocation_data` a été étendue à **28 octets** (`0x1c` octets) :

```c
#define ION_IOC_ALLOC   0xc01c4900  /* _IOWR('I', 0, struct ak_ion_alloc_data) */
#define ION_IOC_FREE    0xc0044901  /* _IOWR('I', 1, struct ak_ion_handle_data) */
#define ION_IOC_SHARE   0xc0084904  /* _IOWR('I', 4, struct ak_ion_fd_data) */

struct ak_ion_alloc_data {
    size_t       len;            /* +0x00: taille demandée en octets */
    size_t       align;          /* +0x04: alignement (ex: 32 octets) */
    unsigned int heap_id_mask;   /* +0x08: 0xff (tous les heaps) */
    unsigned int flags;          /* +0x0c: 4 (ION_FLAG_CACHED / non-cached flag Anyka) */
    int          handle;         /* +0x10: [OUTPUT] handle utilisateur ION */
    uint32_t     paddr;          /* +0x14: [OUTPUT] VRAIE ADRESSE PHYSIQUE MATÉRIELLE ! */
    uint32_t     kaddr;          /* +0x18: [OUTPUT] adresse virtuelle noyau */
};
```

**Preuve d'assemblage (`osal_dma_mem_alloc` dans `anyka_ipc`) :**
- `0x1e5d04`: `mov r0, #4` -> `flags = 4`
- `0x1e5d08`: `mov ip, #32` -> `align = 32`
- `0x1e5d0c`: `mov r3, #255` -> `heap_id_mask = 0xff`
- `0x1e5d18`: `ldr r1, =0xc01c4900` -> `ION_IOC_ALLOC`
- `0x1e5d30`: `ioctl(ion_fd, 0xc01c4900, &alloc_data)`
- `0x1e5d98`: `ldr r2, [sp, #32]` -> lecture du champ `paddr` à l'offset `+0x14` (+20 octets dans la structure) !
- `0x1e5da0`: stockage de `r2` comme adresse physique DMA.

### 4.2 Obtention du Pointeur Virtuel Utilisateur
Une fois le handle obtenu, userspace demande un descripteur de fichier partagé via `ION_IOC_SHARE` (`0xc0084904`), puis effectue un `mmap` classique :

```c
struct ak_ion_fd_data {
    int handle; /* input */
    int fd;     /* output */
};

struct ak_ion_fd_data share = { .handle = alloc_data.handle, .fd = -1 };
ioctl(ion_fd, ION_IOC_SHARE, &share);

void *vaddr = mmap(NULL, alloc_data.len, PROT_READ | PROT_WRITE, MAP_SHARED, share.fd, 0);
```

### 4.3 Cohérence du Cache CPU / DMA
Après l'écriture d'une frame dans le buffer virtuel par le CPU, la cohérence du cache peut être assurée via l'ioctl dma-buf :
- **Ioctl Code :** `0x40106200` (`DMA_BUF_IOCTL_SYNC_AK`, `_IOW('b', 0, struct dma_buf_sync_ak[16])`)
- **Structure (16 octets) :**
  ```c
  struct dma_buf_sync_ak {
      uint64_t flags;   /* Valeur observée dans anyka_ipc : 15 (0x0f) */
      uint32_t offset;  /* Début de la plage */
      uint32_t length;  /* Longueur à synchroniser */
  };
  ```
- **Remarque sur les flags :** Dans Linux mainline standard, `DMA_BUF_SYNC_START` vaut 0 et la structure fait 8 octets. Sur ce noyau BSP Anyka 4.4, la structure fait 16 octets et la valeur `15` (`0x0f`) observée dans `osal_dma_mem_sync_end` (@ `0x001e5e84`) correspond à un flush complet du buffer exporté. De surcroît, comme le buffer ION est alloué avec `flags = 4` (non-cached / write-combine), les écritures CPU atteignent directement la mémoire physique.

### 4.4 Cycle de Vie et Sécurité DMA
Pour prévenir tout plantage noyau (bus fault / page fault) lié à des accès DMA concurrents :
1. **Séparation des responsabilités :**
   - `osd_disable()` : ordonne au matériel Post-Processing de désactiver l'incrustation via `ISP_SUB_CMD_OSD_CTRL` (`enable = 0`).
   - `osd_release()` : libère les allocations ION et unmap la mémoire.
2. **Sas de sécurité matériel :**
   Si l'ioctl de désactivation échoue ou si le matériel a partiellement reçu la configuration, un drapeau `g_osd_hw_referenced` reste positionné à 1. Dans cette situation critique, `osd_release()` **refuse formellement de libérer la mémoire DMA** (conservant le buffer en RAM pour protéger le noyau Linux).
3. **Ordre d'arrêt dans `close_devices()` :**
   `osd_disable()` est appelé en premier -> le streaming VI est arrêté (`STREAMOFF`) -> un délai de 50 ms est observé (drainage de la dernière trame en cours de composition DMA) -> `osd_release()` libère la mémoire en toute sécurité.

---

## 5. Alignements et Contraintes Géométriques

1. **Dimensions :**
   - `width` : multiple de 16 pixels recommandé (pour aligner les octets et les transferts DMA AXI de 128 bits).
   - `height` : multiple de 2 lignes.
2. **Coordonnées :**
   - `start_x` : multiple de 2 (aligné sur les macroblocs/pixels pairs).
   - `start_y` : multiple de 2 (aligné sur les lignes paires, trame NV12 entrelacée).
3. **Mémoire :**
   - `total_buf_size = 3 * slice_size`.
   - `slice_size = (width * height * bpp) / 8` octets.
   - Alignement DMA : 32 octets (taille d'une ligne de cache ARM926).

---

## 6. Faits Confirmés vs Hypothèses Restantes

### Faits Confirmés (100% Vérifiés dans les Binaires)
1. **Canal d'accès ioctl :** L'OSD passe par `g_isp_fd` (`/dev/isp-param-0`) avec `ISP_IOCTL_CMD` (`0xc0cc5616`) et la commande inner `0x4004496d`.
2. **Codes de commandes :**
   - `0x4005490a` = Configuration de la table des 16 couleurs (palette).
   - `0x40045003` = Configuration d'une région OSD.
   - `0x40045004` = Mise à jour du buffer actif.
3. **Format des couleurs :** Mot de 32 bits codé en `(A << 24) | (V << 16) | (U << 8) | Y`.
4. **Tailles des structures :** Strictement 132 octets (`0x84`).
5. **Driver DMA :** `/dev/ion` avec `ION_IOC_ALLOC` (`0xc01c4900`) qui renvoie directement `paddr` physique à l'offset `+0x14`.

### Hypothèses à Vérifier sur Matériel Réel
1. **Délai de prise en compte :** Combien de cycles de trames (1 ou 2 VSYNC) s'écoulent entre l'appel `0x40045004` et l'affichage réel à l'écran.
2. **Persistance lors du switch jour/nuit :** Lorsque `isp_pipeline_init_night()` réinitialise les 24 modules ISP, la table des couleurs ou la région OSD est-elle réinitialisée par le module noyau ? Par sécurité, nous réémettrons la commande `0x4005490a` et `0x40045003` après chaque reload ISP.
