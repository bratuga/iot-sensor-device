# Gravação de configurações — 0.3.26-settings-save

## Sintoma e causa

O botão inferior **Guardar configurações e reiniciar** enviava apenas os campos
principais para `/api/config`. Os tempos do coletor, divisões, associações e grupos
KNX pertencem ao mapa em `heating/layout` e só eram enviados pelo botão separado
**Guardar mapa e reiniciar**. Assim, a mensagem de gravação era verdadeira para
as configurações gerais, mas as alterações do aquecimento ficavam por enviar.

## Comportamento corrigido

- O botão inferior inclui o mapa quando os seus campos foram alterados, junto com
  as configurações gerais (incluindo as proteções térmicas).
- O ESP valida ambos contra os novos grupos de sensores/relés/entradas, para a
  mesma gravação não introduzir colisões KNX.
- Quando existe um mapa alterado, usa a ligação e o mapa atuais para parar a bomba
  e confirmar OFF antes de fechar as válvulas. Só grava depois das confirmações.
- O mapa é relido da NVS após gravar. Se a configuração geral falhar, tenta repor
  o mapa anterior. Falha de gravação/reposição ou timeout OFF não anuncia sucesso
  nem programa reinício. O painel conserva os campos para nova tentativa.
- Uma alteração apenas de configuração geral mantém a gravação e o reinício sem
  esperar pelo router KNX antigo. Isto preserva a recuperação quando esse router
  está indisponível. O arranque confirma OFF através da ligação configurada.
- O botão específico do mapa conserva o seu âmbito. A gravação independente do
  GPIO/ROM também conserva o seu âmbito.
- Antes de mudar de coletor para termóstato, guardar primeiro eventuais alterações
  do mapa; o mapa existente continua preservado para voltar ao modo coletor.

Configuração geral e mapa continuam em suportes distintos (SPIFFS/NVS). A reposição
é uma recuperação de erros detetados, não uma transação atómica entre os dois
suportes em caso de corte de alimentação durante a gravação.

## Reconciliação do PR #7 com main

| Alteração | Situação em main antes desta revisão |
| --- | --- |
| Botão Orbit de 96 px no computador | Pendente; main tinha 118 px |
| Botão de 76 px no telemóvel | Já existente |
| Nome do dispositivo na barra lateral | Pendente |
| Retirar legenda permanente, conservar avisos | Pendente |
| Ajustar texto no interior dos termóstatos | Pendente |
| Carregar diagnóstico ao abrir e após login | Pendente |
| Ocultar Guardar apenas em Diagnóstico | Pendente |
| Recortar a animação e impedir scroll horizontal | Já corrigido em main; preservado |
| Identificador 0.3.23 proposto pelo PR | Superado por 0.3.25; agora 0.3.26-settings-save |

A integração conserva os comandos gerais KNX, envio das temperaturas de ida/retorno,
proteções e sequenciamento do aquecimento, histórico de bomba/temperaturas, correção
da data NTP e diagnóstico/interbloqueios da atualização OTA existentes em main.

## Verificação

- `python scripts/test_host.py`: inclui testes de falhas de persistência e executa
  o próprio `SettingsStore`/`configSaveLoop` do firmware com NVS e feedback simulados.
- Testes DOM e Chromium: alterar tempos e proteção térmica pelo botão inferior,
  recarregar e consultar valores persistidos; erro OFF conserva o rascunho e não
  altera os valores guardados. A gravação só de rede continua sem espera de OFF.
- Regressões OTA/NTP/ArduinoJson e compilação `pio run -e esp32`.

A verificação de navegador usa um dispositivo simulado. Falta instalar no ESP e
confirmar as gravações/reinícios, a flash e os atuadores KNX reais. Não apagar a
flash durante a atualização.
