# Aquecimento geral e temperaturas do coletor — 0.3.23

Em Configuração → KNX → Piso radiante, preencher os dois grupos opcionais:
- **Comando geral**: DPT 1.001, GroupValueWrite 0 para parar todas as divisões; 1 para ativar o controlo e todas as divisões em automático.
- **Estado geral**: DPT 1.001, publica o pedido geral e responde a GroupValueRead. Uma resposta ou escrita neste endereço não comanda o aquecimento.

Guardar com **Guardar mapa do aquecimento**, também disponível junto dos novos campos. Os grupos devem ser distintos e exclusivos. Configurações anteriores sem estes campos continuam válidas.

ON respeita o interruptor geral do equipamento, as confirmações OFF de arranque, os setpoints e as proteções da bomba. Se faltar uma condição de segurança, o comando é recusado e registado nos logs. Repetir ON durante uma pausa térmica não reinicia o ciclo nem contorna a proteção. OFF cancela a retoma e para a bomba antes de fechar válvulas, aguardando os feedbacks existentes. O pedido é persistido para o reinício.

O estado geral é a intenção do controlo: permanece ON durante pausas térmicas/de serviço, mesmo com a bomba parada. Os feedbacks físicos dos atuadores continuam nos seus endereços próprios. Não são feitas leituras periódicas do grupo geral.

## Temperaturas KNX

Em **Funcionalidades → Sensores locais**, selecionar:
- Entrada de água quente — DS18B20 1.
- Retorno — DS18B20 2.

Em **KNX → Sensores · envio**, atribuir a cada uma um grupo exclusivo, DPT 9.001 (°C), e definir envio periódico e/ou por variação. Guardar as configurações. GPIO e ROM de cada sonda ficam em Hardware. São os mesmos dois canais usados no coletor e nas proteções térmicas; não existem publicações duplicadas. Só são enviados valores válidos e recentes, com resposta aos pedidos de leitura KNX.

## Orbit

A animação fica recortada dentro do botão circular; a barra lateral conserva deslocamento vertical e oculta o transbordo horizontal produzido pela rotação.

## Atualizar

Na pasta Windows do projeto, com trabalho local guardado:

```powershell
git switch main
git pull --ff-only
pio run -e esp32
```

OTA: abrir a página do ESP → Configuração → Técnico → Firmware e selecionar `.pio\build\esp32\firmware.bin`.

USB (fechar primeiro o monitor série):

```powershell
pio run -e esp32 -t upload --upload-port COM3
pio device monitor -p COM3 -b 115200
```

Não apagar a flash: isso elimina configurações e histórico.
