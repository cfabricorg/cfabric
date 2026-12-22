// objects.py supplies the call for each layout count and key type.
function sum(rows: any[], rounds: number): number {
    let total = 0;
    for (let r = 0; r < rounds; r++) {
        for (let i = 0; i < rows.length; i++) total += rows[i].x;
    }
    return total;
}

function column(rows: any[], rounds: number, key: string): number {
    let total = 0;
    for (let r = 0; r < rounds; r++) {
        for (let i = 0; i < rows.length; i++) total += rows[i][key];
    }
    return total;
}

function make(n: number, ways: number): any[] {
    const rows: any[] = [];
    for (let i = 0; i < n; i++) {
        const k = i % ways;
        if (k === 0) rows.push({x: i, y: 1});
        else if (k === 1) rows.push({y: 1, x: i});
        else if (k === 2) rows.push({a: 2, b: 3, x: i});
        else if (k === 3) rows.push({x: i});
        else rows.push({z: 4, x: i});
    }
    return rows;
}
