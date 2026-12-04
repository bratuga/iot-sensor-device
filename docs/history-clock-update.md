# Histórico e data local — 0.3.24-clock-text

- A data NTP é copiada para o documento JSON antes de a função terminar. A expressão condicional anterior convertia o buffer local para const char*, que ArduinoJson mantinha por referência, permitindo caracteres corrompidos na resposta. Teste com ArduinoJson real verifica a propriedade da string e a serialização; o mesmo teste rejeita a implementação anterior.
- O histórico conserva temperatura de entrada, retorno e ambiente a cada 20 minutos. Deixa de recolher humidade; o campo binário antigo fica reservado como Missing e a API não expõe os valores antigos. As temperaturas já guardadas continuam compatíveis.
- O gráfico de humidade foi removido. A humidade atual e a publicação KNX continuam disponíveis.
- Mudanças do feedback da bomba são registadas à parte, com precisão de segundos, numa janela máxima de 48 horas e até 384 eventos. Os intervalos ON são faixas roxas contínuas; estados desconhecidos ou falhas de ligação interrompem a faixa.
- O diário usa dois ficheiros SPIFFS alternados com CRC e verificação de leitura, independentemente do intervalo de amostragem das temperaturas. Guarda alterações, com no máximo uma escrita por segundo, e um ponto de observação a cada 20 minutos. Num corte abrupto de alimentação, só é garantido o período até à última observação persistida. No arranque, o intervalo anterior é fechado nessa observação; não se presume funcionamento durante o tempo em que o ESP esteve desligado.
- Dados anteriores têm apenas amostras ON/OFF de 20 minutos: continuam como pontos, sem inventar durações. As novas faixas passam a ser recolhidas depois de instalar esta versão, com relógio válido.

Validação: testes do estado NTP, serialização JSON, eventos ON/OFF, capacidade, retenção, retrocesso do relógio e limites de sessão, testes existentes de controlo e interface, compilação ESP32 e testes Chromium desktop/mobile. As operações de flash e o barramento real devem ser confirmados no equipamento.
