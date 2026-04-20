#!/bin/bash

echo "Limpar estado antigo e matar processos pendentes..."
make clean > /dev/null
make > /dev/null
pkill -f "controller" 2>/dev/null
pkill -f "runner" 2>/dev/null
rm -f /tmp/so_g92* tmp/history.log

echo -e "\n========================================="
echo "1. Iniciar o Controller (2 em paralelo, FAIR)"
echo "========================================="
./controller 2 fair &
CONTROLLER_PID=$!
sleep 1 # Dar tempo para o controller iniciar

echo -e "\n========================================="
echo "2. Teste Básico e Aspas (Fix de Command Line)"
echo "========================================="
./runner -e 1 echo "Teste basico concluido"
./runner -e 1 "echo Teste com aspas concluido"

echo -e "\n========================================="
echo "3. Teste Redirecionamentos (< e >) e Pipes (|)"
echo "========================================="
echo -e "linha 1\nlinha 2\nlinha 3" > tmp/teste_linhas.txt
echo "A correr: wc -l < tmp/teste_linhas.txt > tmp/resultado_wc.txt"
./runner -e 4 "wc -l < tmp/teste_linhas.txt > tmp/resultado_wc.txt"
echo "Resultado wc (deve ser 3):"
cat tmp/resultado_wc.txt

echo -e "\nA correr Pipe: ls -la / | grep tmp | wc -l"
./runner -e 2 "ls -la / | grep tmp | wc -l"

echo -e "\n========================================="
echo "4. Teste de Redireção de Erros (2>)"
echo "========================================="
echo "A correr: ls ficheiro_nao_existe 2> tmp/erros_ls.txt"
./runner -e 5 "ls ficheiro_nao_existe 2> tmp/erros_ls.txt"
echo "Conteúdo de erros_ls.txt:"
cat tmp/erros_ls.txt

echo -e "\n========================================="
echo "5. Teste da Query -c (Estado Executing/Scheduled)"
echo "========================================="
echo "Vamos lançar 3 comandos de 'sleep 2'. O máximo é 2 em paralelo, logo 1 ficará em Schedule."
./runner -e 1 "sleep 2" &
P1=$!
./runner -e 2 "sleep 2" &
P2=$!
./runner -e 3 "sleep 2" &
P3=$!
sleep 0.5 # Deixa os comandos chegarem ao controller

echo -e "Fazendo QUERY ao estado (-c):"
./runner -c

echo "Esperando que os sleeps terminem..."
wait $P1 $P2 $P3

echo -e "\n========================================="
echo "6. Teste de Escalonamento FAIR"
echo "========================================="
echo "Encerrando o controller antigo (-s)..."
./runner -s
wait $CONTROLLER_PID 2>/dev/null

echo "Iniciando novo controller (capacidade 1, FAIR)..."
./controller 1 fair &
CONTROLLER_PID=$!
sleep 1

echo "A empilhar comandos na fila de espera..."
./runner -e 9 "sleep 3" & # O primeiro entra logo e pendura o controller
P1=$!
sleep 0.2
# O resto fica em Scheduled
./runner -e 1 "echo [U1-A]" &
P2=$!
./runner -e 1 "echo [U1-B]" &
P3=$!
./runner -e 2 "echo [U2-A]" &
P4=$!
./runner -e 1 "echo [U1-C]" &
P5=$!
./runner -e 3 "echo [U3-A]" &
P6=$!

echo "Escrevendo output (a ordem de U1, U2, U3 vai alternar graças ao Fair Round-Robin):"
wait $P1 $P2 $P3 $P4 $P5 $P6

echo -e "\n========================================="
echo "7. Verificar Histórico (tmp/history.log)"
echo "========================================="
cat tmp/history.log

echo -e "\n========================================="
echo "8. Teste Final de Shutdown (-s)"
echo "========================================="
./runner -s
wait $CONTROLLER_PID 2>/dev/null
echo "Todos os testes concluídos com sucesso e controller desligado de forma limpa!"
