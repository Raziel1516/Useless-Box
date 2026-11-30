# Useless-Box

Firmware per Waveshare RP2040 Zero controllo 2 servo, 8 NeoPixel, vibro,
SWITCH e pulsante di spegnimento.

# TO DO...:

Ridisegnare tutto facendolo modulare. Creare blocco con elettronica e servo già pronti.
Abbassare il box se si mantiene questo design o ricrearlo a "scrigno".
Aggiungere anche un piccolo display OLED per "mimica/emoji" e messaggi?

# Box

Disegnato in Fusion 360. Realizzato con BambuLab A1 profilo: altezza layer 0,16mm velocità 50%.

# Contenuto

Pin: latch (power on) GP26, switch GP29, power off GP9, sportello GP14, personaggio GP15, LED GP13, vibro GP12
Animazioni: 120 frame massimi, interpolazione servo + colore + vibro per frame
Personalità: 26
Selezione: mashup casuale di azioni (50%), altrimenti personalità pesata sul livello di rabbia (0→4)
Idle : "respiro" LED, più scenette autonome: sbircio, controllo, spiraglio, coperchio pazzo
Timeout: dopo 1 minuto senza switch: sbirciatina, poi latch LOW

# Materiale impiegato

- Batteria 18650
- Modulo TP4056 con USB C per ricarica e sicurezza
- Modulo latch MOSFET (custom PCB dual MOSFET)
- Modulo vibro (si può ometterre)
- Modulo RGB WS2812b (custom PCB)
- Modulo DC-DC BOOST 5V (IN 1-5V; OUT 5V)
- Due pulsanti
- Uno switch a levetta piatta
- Due micro servo MG90S
- Inserti a caldo M2
- 6 viti svasate M2x8mm
- Il pupazzo preferito della vittima
- Biadesivo e colla a caldo
  
## Mashup casuale delle azioni

Per evitare la ripetitività, le animazioni non sono più solo le 26 personalità
fisse: `choosePersonality()` ora genera un **mashup** nel 50% dei casi
(`MASHUP_CHANCE`), lasciando le personalità come camei rari.

- Libreria di **18 azioni riutilizzabili** (`actSlowCreep`, `actFastSnap`,
  `actSlowFake`, `actQuickFake`, `actStare`, `actHide`, `actPeek`, `actFreeze`,
  `actJitter`, `actObserve`, `actTaunt`, `actBow`, `actBlink`, `actSlamDoor`,
  `actDoorFlap`, `actDoorTremble`, `actDoubleCheck`, `actQuickPeek`).
- Tabella `ActionDef` con nome, peso, livello di rabbia preferito e intervallo.
- Ogni mashup mescola **2-4 azioni** diverse (`MASHUP_MIN/MAX_ACTIONS`),
  scelte con peso e **senza ripetizioni** dentro la stessa sequenza.
- L'ultima azione della sequenza precedente viene penalizzata (peso ÷3), così
  due attivazioni consecutive non partono mai dalla stessa azione.
- Il selezionatore è pesato anche sul livello di rabbia, come le personalità:
  azioni brusche compaiono più spesso quando la rabbia è alta.
- `composeMashup()` lascia `RESERVED_FRAMES = 20` slot liberi e chiude sempre
  con `addFinalPress()`: la pressione finale non può essere troncata.

Per rendere tutto più o meno vario basta cambiare `MASHUP_CHANCE`
(0 = solo personalità classiche, 100 = solo mashup) e i pesi nella tabella
`actions[]`. Aggiungere una nuova azione richiede solo scrivere `actNome()` e
una riga nella tabella.


# Quattro azioni sono dedicate allo sportello, per rompere la ripetitività:

- **SPORTELLO PAZZO** (`actDoorFlap`): apre del tutto, poi sbatacchia
  `DOOR_OPEN → DOOR_AJAR → DOOR_CLOSED` per tre volte. Il braccio resta in
  `CHAR_HOME`, quindi non c'è nessun rischio per l'interruttore.
- **TREMOLIO** (`actDoorTremble`): il coperchio oscilla nervosamente tra
  `DOOR_AJAR` e `DOOR_SLIT`, senza mai aprirsi del tutto.
- **RICONTROLLO** (`actDoubleCheck`): socchiude, chiude, poi si affaccia
  davvero e richiude.
- **SBIRCIATA LAMPO** (`actQuickPeek`): apre, guarda un istante e richiude.

# Scenette autonome (switch OFF)

La macchina non resta più immobile come un soprammobile. Quando è ferma e lo
switch è OFF, ogni 8-20 secondi può fare una scenetta breve da sola:

- **SBIRCIO**: apre uno spiraglio, si affaccia, rientra e richiude.
- **CONTROLLO**: apre, guarda fuori, rientra e richiude.
- **SPIROGOLIO**: solo un'apertura minima, come un respiro.
- **COPERCHIO PAZZO**: apre e sbatacchia il coperchio più volte.
