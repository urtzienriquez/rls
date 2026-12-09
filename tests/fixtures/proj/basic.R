library(stats)
# Data ----
df <- data.frame(alpha = 1:3, beta = c("a", "b", "c"))
scale_it <- function(x, factor = 2, ...) {
  y <- x * factor
  inner <- function(z) z + y
  inner(y)
}
for (i in 1:3) print(i)
total <- scale_it(df$alpha, factor = 3)
## Model ----
fit <- lm(alpha ~ 1, data = df)
