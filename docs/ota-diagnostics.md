# OTA — 0.3.25-ota-diagnostics

Antes do upload, a página consulta uma API autenticada para verificar se o equipamento está disponível, se a bomba e os circuitos confirmaram OFF e qual o espaço da partição OTA. Mantém a validação de identidade e a verificação de segurança no início do upload, pois o estado pode mudar depois da consulta.

A versão anterior devolvia "Firmware incompativel, incompleto ou invalido" mesmo quando não iniciava o upload por o aquecimento estar ativo. A nova versão distingue essa condição de ficheiro incompleto, identidade incompatível, falta de espaço e erros do SDK. Preserva a causa antes de abortar a escrita e regista-a na série/diagnóstico. A página apresenta o texto do erro JSON, sem expor o envelope.

Para atualizar uma versão anterior:
1. No Painel, desligar o controlo em Aquecimento · divisões.
2. Aguardar feedback OFF da bomba e dos circuitos.
3. Voltar a Técnico e selecionar o firmware.bin compilado.
4. Se a versão antiga continuar a recusar o ficheiro, instalar esta correção por USB para obter o diagnóstico concreto, sem apagar a flash.

Não foi removida a verificação de compatibilidade nem a exigência de confirmação das saídas OFF. Não é feita instalação em hardware através dos testes automáticos; os uploads do teste de navegador usam um dispositivo simulado.
