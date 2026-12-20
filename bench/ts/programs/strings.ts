function work(rounds: number): number {
    let total = 0;
    let text = "alpha,beta,gamma,delta";
    for (let i = 0; i < rounds; i++) {
        const line = text + ":" + i;
        total += line.indexOf("gamma") + line.length;
        total += line.slice(0, 5).length;
        if (line.length > 100) text = "alpha,beta,gamma,delta";
    }
    return total;
}

console.log(work(150000));
