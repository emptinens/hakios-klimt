# Хост-контроллер xHCI (`0x16700000`, `xhci-mtk-hcd-v2.ko`)

Источники доказательств: `dumps/phone.dts` (L10945–11010), `dumps/usb/disasm_xhci_mtk.txt` (`xhci_mtk_probe`, `xhci_mtk_host_enable`, `xhci_mtk_quirks`, `xhci_mtk_apply_quirk`, `xhci_mtk_setup`, `xhci_mtk_suspend`, `xhci_mtk_resume`, `usb_wakeup_set`, `xhci_mtk_halt_and_cleanup`).

---

## 1. Аппаратные ресурсы xHCI на MT6991 (`klimt`)

В DT узел `xhci0@16700000` является дочерним узлом `usb0@16701000` (поднимается `of_platform_populate` внутри `mtu3_probe` или через role-switch в `ssusb_host_init`):

- **Compatible**: `"mediatek,mtk-xhci"`
- **MMIO `mac`**: `0x16700000 .. 0x16700fff` (размер `0x1000` — стандартные xHCI Capability / Operational / Runtime / Doorbell / PortSC регистры)
- **MMIO `ippc`**: общий блок `0x16703e00 .. 0x16703eff` (если `xhci` probe вызывается автономно)
- **Прерывание**: `interrupts = <0x00 0x258 0x04 0x00>` -> SPI `0x258` (600) -> **GICv3 INTID 632** (Level High)
- **Тактирование**: в `xhci0` прописан `<0x12b>` (`clk26m`), но `xhci-mtk-hcd-v2` опционально запрашивает 6 тактов (`sys_ck`, `xhci_ck`, `ref_ck`, `mcu_ck`, `dma_ck`, `frmcnt_ck`), а основные `sys_ck`/`host_ck` (`vlp_cksys` `0x22/0x23`) и `frmcnt_ck` (`cksys` `0x24`) управляются родительским `ssusb` (`mtu3`).
- **Свойства DT**: `usb3-lpm-capable`, `imod-interval-ns` (по умолчанию в драйвере `5000` нс, если не задано иное).
- **Audio Offload**: в DT присутствует `mediatek,usb-offload`, драйвер связывается с `usb_offload.ko` (передача изохронного USB-аудио через ADSP SRAM/DRAM и IPI; для базового host bring-up в HakiOS не требуется и в `xhci_mtk_probe` является опциональным).

---

## 2. Инициализация и особенности MediaTek xHCI (`xhci-mtk-hcd-v2.ko`)

### 2.1. Включение хост-секции в IPPC (`ssusb_host_enable` / `xhci_mtk_host_enable`)
Перед тем как стандартный стек xHCI прочитает Capability-регистры `0x16700000`:
1. В `IPPC + 0x04` (`SSUSB_IP_PW_CTRL1`) сбросить `bit 0` (`IP_HOST_PDN = 0`).
2. Для всех активных U3-портов (`p = 0`, если не замаскирован в `u3p-dis-msk`):
   - в `IPPC + 0x30 + 8*p` (`U3_CTRL(p)`) очистить `bits [2:0]` и выставить `bit 2` (`0x4`, `PORT_HOST_EN`) (для отключённых портов — установить `PORT_PDN = 1`).
3. Для всех активных U2-портов (`p = 0`):
   - в `IPPC + 0x50 + 8*p` (`U2_CTRL(p)`) выставить `bit 9` (`0x200` `U2_PORT_HOST_EN`) + `bit 2` (`0x4`), сбросить `PDN/SLEEP` (`bits [1:0]`).
   - В `ssusb_set_force_mode(HOST)` дополнительно выставляется `bit 11` (`0x800`) в `U2_CTRL(0)`.
4. Дождаться стабильности тактов хоста в `IPPC + 0x10` (`IP_PW_STS1`) с маской `0x501 | ((u3_active ? 1<<16 : 0) | ...)` — пока не установится бит стабильности `XHCI_RST_B` / `U3_MAC_RST_B`.
5. При наличии `utmi-width == 16` и `u2p_num == 2`: настроить `IPPC + 0x9c` (`SYS_CK_CTRL`, биты `3` и `4`).

### 2.2. Quirk-и MediaTek xHCI (`xhci_mtk_quirks` & `xhci_mtk_setup`)
В `disasm_xhci_mtk.txt` зафиксировано:
- Базовая маска quirk'ов xHCI, выставляемая `xhci_mtk_quirks`: **`0x200010`** (`XHCI_MTK_HOST | XHCI_SPURIOUS_SUCCESS` / внутренние флаги MediaTek для bandwidth scheduler `xhci_mtk_sch_*` и LPM/trust-td). В зависимости от DT-свойств могут добавляться `0x800` (`XHCI_RESET_ON_RESUME`), `0x20000000` (`XHCI_LPM_SUPPORT`), `0x80000`.
- **`xhci_mtk_sch_init`**: программный планировщик периодических эндпоинтов (TT/LS/FS/HS/SS bandwidth allocation), обязательный в Linux из-за особенностей аппаратного планировщика MTK при подключении хабов и изохронных устройств. Для одиночных Bulk/HID устройств напрямую на root-hub достаточно стандартных xHCI команд, если не превышать лимит periodic slots.
- В `xhci_mtk_apply_quirk` зашит специфичный USB-core quirk `0x210` для устройства `VID=0x12d1, PID=0x3a07`.
- **DMA**: xHCI поддерживает 64-битные/36-битные адреса (Capability `HCCPARAMS1` AC64; для согласованности с SoC fabric на MT6991 безопасно использовать 36-битную физическую адресацию `<= 0xfffffffff`, если AC64=1; при создании `usb_create_shared_hcd` драйвер проверяет число портов и регистрирует как USB2 root-hub, так и USB3 SuperSpeed root-hub).

### 2.3. Переход Device <-> Host и питание VBUS
xHCI **не подаёт 5V на порт Type-C сам по себе**:
1. При подключении Type-C кабеля/переходника в роли Source (обнаружен `Rd` на CC1/CC2) `tcpc_mt6379` уведомляет `extcon-mtk-usb`.
2. `extcon-mtk-usb` (если устройство — внешний потребитель OTG):
   - выставляет gpio/зарядному тракту режим OTG (`mt6379_otg_regulator_enable`, подробнее в [05-typec-tcpc-pd-vbus.md](05-typec-tcpc-pd-vbus.md)), подавая 5V на VBUS;
   - вызывает `usb_role_switch_set_role(..., USB_ROLE_HOST)`.
3. `mtu3` в `ssusb_mode_sw_work_v2` / `ssusb_set_mode`:
   - останавливает device-секцию (`mtu3_device_disable`, `IPPC + 0x08` PDN=1, снимает `SOFT_CONN`);
   - включает `ssusb_host_enable` (см. п. 2.1);
   - переключает `usb_dp_selector` (если требуется по ориентации) и `u2phy0`/`u3phy0` в режим `PHY_MODE_USB_HOST` (что применяет отдельные host-настройки `host_rx_sqth`, `host_discth`, `host_intr_ofs`, `host_term_ofs` — критично для корректного High-Speed Host chirp и обнаружения отключения!).

---

## 3. Suspend / Resume / Cleanup
- `xhci_mtk_halt_and_cleanup`: останавливает xHCI (`xhci_halt`), ждёт остановки, отключает хост в IPPC (`IP_HOST_PDN = 1` в `IPPC + 0x04`).
- `xhci_mtk_suspend` / `resume`: при `usb_wakeup_set` использует `usbwkcfg_ao_clk@167a0000 + 0x200` (`version 0x69`). При простом bring-up в HakiOS достаточно держать runtime PM отключённым (`IP_HOST_PDN = 0`, `PORT_PDN = 0`).
