# Instalação — ideaspark ESP32 1,14" ST7789

Este guia instala e compila o Muse Gadget SDK para a placa ideaspark ESP32
com display IPS ST7789 de 1,14" (135x240), USB-C e CH340.

## 1. Pré-requisitos

- Python 3.9 ou mais recente
- Git
- USB-C para USB-A/cabo de dados
- ESP-IDF v5.x instalado
- Driver CH340 instalado (Windows)
- Conta Muse com SDK token (`mgst_...`)

## 2. Instalar ESP-IDF

Siga o guia oficial da Espressif para o seu sistema operacional:

https://docs.espressif.com/projects/esp-idf/en/stable/esp32/get-started/

No Linux/macOS:

```bash
git clone -b v5.5 --recursive https://github.com/espressif/esp-idf.git
cd esp-idf
./install.sh esp32
. ./export.sh
```

No Windows, use o **ESP-IDF Installer** e abra o **ESP-IDF 5.x PowerShell**.

## 3. Clonar o fork

```bash
git clone https://github.com/steeweklein96/muse-gadget-sdk.git
cd muse-gadget-sdk
git checkout ideaspark-114
```

## 4. Aplicar o patch de tela

O patch adapta o backend ST7789 para a tela de 135x240:

```bash
git apply esp32/devices/ideaspark-114-display.patch
```

## 5. Configurar o SDK token

Obtenha o token em:

https://gadgets.muse.ai/

Account > SDK tokens > criar token.

Você pode definir o token no build:

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.ideaspark_114" \
  -D CONFIG_GADGET_SDK_TOKEN="mgst_SEU_TOKEN" build
```

Ou enviar depois pela serial:

```text
>sdk_token=mgst_SEU_TOKEN
```

## 6. Compilar

```bash
cd esp32
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.ideaspark_114" build
```

## 7. Verificar a porta USB

Linux/macOS:

```bash
ls /dev/ttyUSB* /dev/ttyACM*
```

Windows:

- Abra o Gerenciador de Dispositivos
- Procure por "USB-SERIAL CH340"
- Anote a porta COM (ex.: COM5)

## 8. Gravar na placa

Segure **BOOT**, toque em **EN/RST**, solte **BOOT** e mantenha o cabo conectado.

Linux/macOS:

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.ideaspark_114" \
  -p /dev/ttyUSB0 flash monitor
```

Windows:

```powershell
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.ideaspark_114" `
  -p COM5 flash monitor
```

## 9. Parear com o Muse

1. Instale o app Muse no celular.
2. Ative o Developer mode nas configurações do app.
3. No app, inicie o pareamento.
4. No monitor serial, aceite o pareamento com o botão BOOT quando solicitado.
5. Conecte o Wi-Fi pela serial ou pelo app.

## 10. Solução de problemas

| Problema | Solução |
|---|---|
| Tela apagada | Confirme o backlight em GPIO32 e verifique a alimentação |
| Tela com cores erradas | Confirme se o painel é ST7789 e se o patch foi aplicado |
| Porta não aparece | Instale o driver CH340 e troque o cabo USB |
| Falha ao gravar | Segure BOOT, toque EN/RST e solte BOOT antes do flash |
| Wi-Fi não conecta | Confira SSID/senha e use `idf.py monitor` para ver logs |
| Pareamento falha | Confirme que o SDK token foi configurado e que o Developer mode está ativo |

## 11. Pinagem da placa

| Sinal | GPIO |
|---|---:|
| MOSI | 23 |
| SCLK | 18 |
| CS | 15 |
| DC | 2 |
| RST | 4 |
| Backlight | 32 |
| BOOT | 0 |

## 12. Verificar o tamanho do flash

```bash
esptool.py --port /dev/ttyUSB0 flash_id
```

Se o flash for 8 MB, altere no `sdkconfig.ideaspark_114`:

```ini
CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y
CONFIG_ESPTOOLPY_FLASHSIZE="8MB"
```

## 13. Gerar release local

Após o build bem-sucedido:

```bash
cd ..
mkdir -p release
cp esp32/build/*.bin release/ 2>/dev/null || true
cp esp32/build/partition_table/*.bin release/ 2>/dev/null || true
cp esp32/devices/sdkconfig.ideaspark_114 release/
cp esp32/devices/ideaspark-114-display.patch release/
cp esp32/devices/ideaspark-114.md release/
cd release
zip -r ../muse-ideaspark-114-local.zip .
```

No Windows PowerShell:

```powershell
Compress-Archive -Path release\* -DestinationPath muse-ideaspark-114-local.zip
```