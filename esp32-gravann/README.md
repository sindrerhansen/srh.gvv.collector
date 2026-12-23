# Måling av gråvannsveksleren med ESP32-C3 SuperMini

Teller pulser fra vannmåleren, leser tre DS18B20 og regner ut spart energi. Sender foreløpig ikke data ut av huset.

| Pinne | Kobles til |
| --- | --- |
| 1 | Dataledning for temperaturfølerne, med 4,7 kΩ til 3,3 V |
| 3 | Pulser fra vannmåleren. Maks 3,3 V. |
| 10 | Brukes av pulstesten. Skal stå åpen. |

Pinne 2, 8 og 9 styrer oppstarten av kortet og skal stå ledige.

## Bygge og legge inn

Med [PlatformIO](https://platformio.org): `pio run -t upload --upload-port COMx`, deretter `pio device monitor`.

## Wi-Fi

Kortet lager nettet `Gravann-oppsett` når det ikke finner et kjent nett. Koble til med mobilen og velg nett der. Passordet lagres bare på kortet.

## Kommandoer over USB (115200)

- `status`: målinger som JSON. Samme svar på `http://<adressen til kortet>/`.
- `folere`: viser temperaturfølerne som er funnet.
- `rolle inn|ut|tank <nr>`: velger hvilken føler som er hvilken.
- `test [pulser] [Hz]`: lager et kjent antall pulser mens temperaturavlesningen går, og sjekker at alle blir talt. Krever ingen kobling.
- `wifi-glem`: glemmer Wi-Fi-nettet.
